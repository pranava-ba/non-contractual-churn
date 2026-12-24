// ParetoNBD.exe -- starts the whole forecasting service on one machine and opens it in the browser.
//
// A packaged install keeps everything next to this exe:
//   bin\api_server.exe, bin\worker.exe   the C++ service
//   pg\                                   portable PostgreSQL (bin\, lib\, share\)
//   redis\redis-server.exe                portable Redis for Windows
//   node\node.exe + frontend\             the web UI (SvelteKit adapter-node build)
//   python\python.exe + src\              optional: the high-precision (MCMC) sampler
//   models\, db\schema.sql, sample\       the ONNX model, the schema, the sample data
//
// The launcher keeps its data (database, uploads, logs) under %LOCALAPPDATA%\ParetoNBD, picks free
// ports on 127.0.0.1 (nothing is reachable from the network), starts the services in order, waits
// for each, opens the browser, and stops everything when its window is closed. Every child runs in
// a job object that kills it if the launcher dies, so a crash never leaves services behind.
//
// Options (for testing): --data-dir <dir>   --no-browser   --stop-after-ready
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

HANDLE g_quit = nullptr;       // set by the console handler
HANDLE g_job = nullptr;
std::ofstream g_log;
fs::path g_data_dir;

void Log(const std::string& msg) {
    std::cout << msg << std::endl;
    if (g_log) g_log << msg << std::endl;
}

std::wstring W(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string U8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

BOOL WINAPI OnConsoleEvent(DWORD) {
    // Ctrl+C, Ctrl+Break, the window's close button, logoff, shutdown: stop cleanly.
    SetEvent(g_quit);
    Sleep(15000);  // Windows ends the process shortly after this returns for a close event
    return TRUE;
}

// ---- environment and process helpers -------------------------------------------------------

using Env = std::map<std::wstring, std::wstring>;

Env CurrentEnv() {
    Env env;
    LPWCH block = GetEnvironmentStringsW();
    for (LPWCH p = block; *p != L'\0'; p += wcslen(p) + 1) {
        std::wstring kv = p;
        auto eq = kv.find(L'=', 1);  // a leading '=' is a drive-cwd entry such as =C:
        if (eq == std::wstring::npos) continue;
        env[kv.substr(0, eq)] = kv.substr(eq + 1);
    }
    FreeEnvironmentStringsW(block);
    return env;
}

std::wstring EnvBlock(const Env& env) {
    std::wstring b;
    for (const auto& [k, v] : env) b += k + L"=" + v + L'\0';
    b += L'\0';
    return b;
}

std::wstring Quote(const fs::path& p) { return L"\"" + p.wstring() + L"\""; }

struct Child {
    HANDLE process = nullptr;
    std::string name;
    bool Alive() const {
        return process != nullptr && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    }
};

// Starts `cmdline` with stdout/stderr appended to logs\<name>.log. No console window.
bool Spawn(Child& child, const std::string& name, const std::wstring& cmdline, const fs::path& cwd,
           const Env& env, bool wait, DWORD* exit_code = nullptr, DWORD timeout_ms = INFINITE) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    fs::create_directories(g_data_dir / "logs");
    HANDLE log = CreateFileW((g_data_dir / "logs" / (name + ".log")).c_str(), FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = INVALID_HANDLE_VALUE;
    si.hStdOutput = log;
    si.hStdError = log;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = cmdline;  // CreateProcess may modify the buffer
    std::wstring block = EnvBlock(env);
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, block.data(),
                                   cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) {
        Log("  could not start " + name + " (error " + std::to_string(GetLastError()) + ")");
        return false;
    }
    CloseHandle(pi.hThread);
    child.process = pi.hProcess;
    child.name = name;
    if (wait) {
        if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
            if (exit_code) *exit_code = 1;
        } else if (exit_code) {
            GetExitCodeProcess(pi.hProcess, exit_code);
        }
        CloseHandle(pi.hProcess);
        child.process = nullptr;
    }
    return true;
}

void Stop(Child& c) {
    if (c.process == nullptr) return;
    if (c.Alive()) {
        TerminateProcess(c.process, 0);
        WaitForSingleObject(c.process, 5000);
    }
    CloseHandle(c.process);
    c.process = nullptr;
}

// ---- ports and readiness -------------------------------------------------------------------

bool PortFree(int port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    // No SO_REUSEADDR: on Windows that would let us "bind" a port another process is listening on.
    const bool ok = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    closesocket(s);
    return ok;
}

int PickPort(int preferred) {
    for (int p = preferred; p < preferred + 200; ++p) {
        if (PortFree(p)) return p;
    }
    return 0;
}

// Opens a TCP connection to 127.0.0.1:port; when `http_path` is set, sends a GET and requires
// an HTTP status line back. True when the service answers.
bool Answers(int port, const char* http_path) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    DWORD tmo = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bool ok = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    if (ok && http_path != nullptr) {
        const std::string req = std::string("GET ") + http_path + " HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
        send(s, req.data(), static_cast<int>(req.size()), 0);
        char buf[16] = {};
        const int n = recv(s, buf, sizeof(buf) - 1, 0);
        ok = n >= 5 && std::string(buf, 5) == "HTTP/";
    }
    closesocket(s);
    return ok;
}

// Waits up to `seconds` for the service to answer; gives up early if `child` exits or quit is set.
bool WaitReady(const Child& child, int port, const char* http_path, int seconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (WaitForSingleObject(g_quit, 0) == WAIT_OBJECT_0) return false;
        if (child.process != nullptr && !child.Alive()) return false;
        if (Answers(port, http_path)) return true;
        std::this_thread::sleep_for(300ms);
    }
    return false;
}

std::string RandomHex(int bytes) {
    std::vector<unsigned char> buf(bytes);
    BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (unsigned char b : buf) {
        out += hex[b >> 4];
        out += hex[b & 15];
    }
    return out;
}

std::string ReadSetting(const fs::path& file, const std::string& key) {
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind(key + "=", 0) == 0) return line.substr(key.size() + 1);
    }
    return "";
}

void Fail(const std::string& msg) {
    Log("");
    Log("ERROR: " + msg);
    Log("Details are in " + U8((g_data_dir / "logs").wstring()));
    Log("Press Enter to close this window.");
    std::string dummy;
    std::getline(std::cin, dummy);
}

}  // namespace

int main(int argc, char** argv) {
    bool open_browser = true;
    bool stop_after_ready = false;
    fs::path data_dir;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--no-browser") open_browser = false;
        else if (a == "--stop-after-ready") stop_after_ready = true;
        else if (a == "--data-dir" && i + 1 < argc) data_dir = fs::path(W(argv[++i]));
    }
    SetConsoleTitleW(L"Pareto/NBD CLV Forecasts - close this window to stop");
    SetConsoleOutputCP(CP_UTF8);

    wchar_t exe_buf[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(std::size(exe_buf)));
    const fs::path home = fs::path(exe_buf).parent_path();
    if (data_dir.empty()) {
        wchar_t* local = nullptr;
        size_t len = 0;
        _wdupenv_s(&local, &len, L"LOCALAPPDATA");
        data_dir = (local ? fs::path(local) : home) / L"ParetoNBD";
        free(local);
    }
    g_data_dir = fs::absolute(data_dir);
    fs::create_directories(g_data_dir / "logs");
    g_log.open(g_data_dir / "logs" / "launcher.log", std::ios::app);

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    // One instance per data directory: a second launch just opens the running one.
    const std::wstring mutex_name =
        L"Local\\ParetoNBD_" + std::to_wstring(std::hash<std::wstring>{}(g_data_dir.wstring()));
    HANDLE instance = CreateMutexW(nullptr, TRUE, mutex_name.c_str());
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        const std::string url = ReadSetting(g_data_dir / "running.txt", "url");
        Log("Pareto/NBD is already running" + (url.empty() ? std::string() : " at " + url) + ".");
        if (!url.empty() && open_browser) ShellExecuteW(nullptr, L"open", W(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        Sleep(2500);
        return 0;
    }

    g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(OnConsoleEvent, TRUE);

    // Children die with us, whatever happens to this process.
    g_job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl{};
    jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &jl, sizeof(jl));
    AssignProcessToJobObject(g_job, GetCurrentProcess());

    Log("");
    Log("Pareto/NBD CLV Forecasts");
    Log("------------------------");
    Log("Data folder: " + U8(g_data_dir.wstring()));

    const fs::path pg_bin = home / "pg" / "bin";
    const fs::path pg_data = g_data_dir / "pg";
    const fs::path settings = g_data_dir / "settings.txt";
    for (const fs::path& need : {home / "bin" / "api_server.exe", home / "bin" / "worker.exe",
                                 pg_bin / "postgres.exe", home / "redis" / "redis-server.exe",
                                 home / "node" / "node.exe", home / "frontend" / "build" / "index.js",
                                 home / "models" / "amortizer_mlp.onnx", home / "db" / "schema.sql"}) {
        if (!fs::exists(need)) {
            Fail("This install is incomplete: " + U8(need.wstring()) + " is missing. Please unzip the whole package again.");
            return 1;
        }
    }

    // First run: a database password, kept in the data folder (nothing else can reach the database
    // anyway: it listens on 127.0.0.1 only).
    std::string pw = ReadSetting(settings, "pg_password");
    if (pw.empty()) {
        pw = RandomHex(16);
        std::ofstream(settings) << "pg_password=" << pw << "\n";
    }

    Env base = CurrentEnv();
    Child pg, redis, api, worker, web;

    auto cleanup = [&] {
        Log("Stopping...");
        Stop(web);
        Stop(worker);
        Stop(api);
        if (fs::exists(pg_data / "postmaster.pid")) {
            Env env = base;
            DWORD code = 0;
            Child tmp;
            Spawn(tmp, "pg_stop", Quote(pg_bin / "pg_ctl.exe") + L" stop -D " + Quote(pg_data) + L" -m fast -w -t 30",
                  home, env, true, &code, 40000);
        }
        Stop(pg);
        Stop(redis);
        DeleteFileW((g_data_dir / "running.txt").c_str());
    };

    // ---- PostgreSQL ----
    Log("Starting the database...");
    if (!fs::exists(pg_data / "PG_VERSION")) {
        Log("  first run: creating the database (this takes a few seconds)");
        const fs::path pwfile = g_data_dir / "pg_init_password.tmp";
        std::ofstream(pwfile) << pw << "\n";
        Env env = base;
        DWORD code = 1;
        Child tmp;
        Spawn(tmp, "initdb",
              Quote(pg_bin / "initdb.exe") + L" -D " + Quote(pg_data) + L" -U pareto_nbd -A scram-sha-256 --pwfile=" +
                  Quote(pwfile) + L" -E UTF8 --no-locale",
              home, env, true, &code, 180000);
        std::error_code ec;
        fs::remove(pwfile, ec);
        if (code != 0) {
            Fail("The database could not be created (initdb exit code " + std::to_string(code) + ").");
            return 1;
        }
    }
    const int pg_port = PickPort(54329);
    const int redis_port = PickPort(63790);
    const int api_port = PickPort(18080);
    const int web_port = PickPort(5183);
    if (!pg_port || !redis_port || !api_port || !web_port) {
        Fail("No free local ports were found.");
        return 1;
    }
    {
        Env env = base;
        env[L"PGPASSWORD"] = W(pw);
        if (!Spawn(pg, "postgres",
                   Quote(pg_bin / "postgres.exe") + L" -D " + Quote(pg_data) + L" -p " + std::to_wstring(pg_port) +
                       L" -c listen_addresses=127.0.0.1 -c max_connections=60",
                   home, env, false) ||
            !WaitReady(pg, pg_port, nullptr, 90)) {
            Fail("The database did not start.");
            cleanup();
            return 1;
        }
        DWORD code = 0;
        Child tmp;
        // Fails harmlessly with "already exists" after the first run.
        Spawn(tmp, "createdb",
              Quote(pg_bin / "createdb.exe") + L" -h 127.0.0.1 -p " + std::to_wstring(pg_port) +
                  L" -U pareto_nbd pareto_nbd",
              home, env, true, &code, 60000);
    }

    // ---- Redis ----
    Log("Starting the job queue...");
    fs::create_directories(g_data_dir / "redis");
    if (!Spawn(redis, "redis",
               Quote(home / "redis" / "redis-server.exe") + L" --port " + std::to_wstring(redis_port) +
                   L" --bind 127.0.0.1 --save \"\" --appendonly no --dir " + Quote(g_data_dir / "redis"),
               home, base, false) ||
        !WaitReady(redis, redis_port, nullptr, 30)) {
        Fail("The job queue did not start.");
        cleanup();
        return 1;
    }

    // ---- the API and the worker ----
    Env svc = base;
    svc[L"PARETO_DB_CONN"] = W("host=127.0.0.1 port=" + std::to_string(pg_port) +
                               " dbname=pareto_nbd user=pareto_nbd password=" + pw);
    svc[L"PARETO_REDIS_URI"] = W("redis://127.0.0.1:" + std::to_string(redis_port));
    svc[L"PARETO_API_HOST"] = L"127.0.0.1";
    svc[L"PARETO_API_PORT"] = std::to_wstring(api_port);
    svc[L"PARETO_UPLOAD_DIR"] = (g_data_dir / "uploads").wstring();
    svc[L"PARETO_NBD_SCHEMA_PATH"] = (home / "db" / "schema.sql").wstring();
    svc[L"PARETO_MODELS_DIR"] = (home / "models").wstring();
    if (fs::exists(home / "python" / "python.exe") && fs::exists(home / "src" / "mcmc_cli.py")) {
        svc[L"PARETO_PYTHON"] = (home / "python" / "python.exe").wstring();
        svc[L"PARETO_MCMC_CLI"] = (home / "src" / "mcmc_cli.py").wstring();
    }
    // The bundled DLLs sit next to the exes; keep them first on the path for the children.
    svc[L"PATH"] = (home / "bin").wstring() + L";" + svc[L"PATH"];

    Log("Starting the forecasting service...");
    if (!Spawn(api, "api_server", Quote(home / "bin" / "api_server.exe"), g_data_dir, svc, false) ||
        !WaitReady(api, api_port, "/healthz", 90)) {
        Fail("The forecasting service did not start.");
        cleanup();
        return 1;
    }
    if (!Spawn(worker, "worker", Quote(home / "bin" / "worker.exe"), g_data_dir, svc, false)) {
        Fail("The forecast worker did not start.");
        cleanup();
        return 1;
    }

    // ---- the web UI ----
    Log("Starting the web interface...");
    Env webenv = base;
    webenv[L"PORT"] = std::to_wstring(web_port);
    webenv[L"HOST"] = L"127.0.0.1";
    webenv[L"ORIGIN"] = W("http://127.0.0.1:" + std::to_string(web_port));
    webenv[L"API_BASE_URL"] = W("http://127.0.0.1:" + std::to_string(api_port));
    // "Quit app" in the web page: the UI creates this file and the loop below stops everything.
    const fs::path quit_file = g_data_dir / "quit.request";
    std::error_code ignored;
    fs::remove(quit_file, ignored);
    webenv[L"PARETO_QUIT_FILE"] = quit_file.wstring();
    webenv[L"BODY_SIZE_LIMIT"] = L"Infinity";  // the API enforces its own 100 MB upload limit
    if (!Spawn(web, "web", Quote(home / "node" / "node.exe") + L" build", home / "frontend", webenv, false) ||
        !WaitReady(web, web_port, "/", 60)) {
        Fail("The web interface did not start.");
        cleanup();
        return 1;
    }

    const std::string url = "http://127.0.0.1:" + std::to_string(web_port);
    std::ofstream(g_data_dir / "running.txt") << "url=" << url << "\n";
    Log("");
    Log("Ready:  " + url);
    Log("A browser window is opening. Keep THIS window open while you use the app;");
    Log("close it (or press Ctrl+C) to stop.");
    if (open_browser) ShellExecuteW(nullptr, L"open", W(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (stop_after_ready) SetEvent(g_quit);

    // Run until asked to quit or a service dies.
    while (WaitForSingleObject(g_quit, 1000) == WAIT_TIMEOUT) {
        if (fs::exists(quit_file, ignored)) {
            Log("Quit was chosen in the app. Stopping...");
            fs::remove(quit_file, ignored);
            break;
        }
        for (Child* c : {&pg, &redis, &api, &worker, &web}) {
            if (!c->Alive()) {
                Log("The " + c->name + " process stopped unexpectedly. See " + U8((g_data_dir / "logs" / (c->name + ".log")).wstring()));
                SetEvent(g_quit);
            }
        }
    }
    cleanup();
    CloseHandle(instance);
    WSACleanup();
    return 0;
}
