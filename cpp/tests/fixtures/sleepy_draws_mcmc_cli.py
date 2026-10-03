import argparse, time

p = argparse.ArgumentParser()
p.add_argument("--cohort"); p.add_argument("--out"); p.add_argument("--draws")
a, _ = p.parse_known_args()
# Writes a partial draws file, then hangs until the caller's timeout kills it.
open(a.draws, "wb").write(b"partial")
time.sleep(60)
