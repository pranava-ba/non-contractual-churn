PARETO/NBD CLV FORECASTS  -  sample build
==========================================

What it does
  Upload a CSV of your customers' purchases. For every customer you get the chance they are
  still active, the purchases to expect over the next 52 weeks, and their lifetime value (CLV),
  with a check of how well the forecasts hold up on your own history.

How to start
  1. Unzip this folder anywhere (a path without special permissions, for example your Desktop
     or Documents). Keep the folder's contents together.
  2. Double-click  ParetoNBD.exe.
     A black window opens and your browser opens the app after a few seconds. The first start
     takes about 20 seconds because it creates its own private database.
  3. On the first visit a short tutorial explains the file format and the results. Tick
     "Don't show this again" to hide it; the Help button (bottom of the left-hand list) brings it back.
  4. No data yet? Click "Try the sample data", or open "More sample datasets" under it.

  The "Quit app" button (bottom of the left-hand list) stops the app.

How to stop
  Click "Quit app", or close the black window (or press Ctrl+C in it). The app stops completely.

Your data
  Everything stays on this computer. The app listens on 127.0.0.1 only, so other machines cannot
  reach it. Your database, uploads and logs live in  %LOCALAPPDATA%\ParetoNBD  (paste that in
  the File Explorer address bar). Deleting that folder removes everything the app stored.
  When you upload, "Advanced options" sets how long your file is kept, and you can delete any
  forecast and its data from its "Model health" tab.

Your file
  A CSV with a header row and these columns (names must match exactly):
    customer_id        any text or number
    transaction_date   for example 2024-03-17
    amount             optional: money spent; without it you get no CLV figures
  One row per purchase.

If something goes wrong
  - "No free local ports" or the browser shows nothing: close other copies of the app and retry.
  - The black window closes at once: run ParetoNBD.exe from a Command Prompt to read the message,
    or look at the files in  %LOCALAPPDATA%\ParetoNBD\logs .
  - Antivirus software sometimes asks about ParetoNBD.exe, postgres.exe and redis-server.exe:
    this build is not code-signed, so allow them for this folder.

System: Windows 10 or 11, 64-bit, about 2 GB free disk space and 4 GB of memory.
This is a pre-release sample; please send the logs folder with any bug report.
