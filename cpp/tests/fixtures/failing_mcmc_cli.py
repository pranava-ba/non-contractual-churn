import argparse, sys

p = argparse.ArgumentParser()
p.add_argument("--cohort"); p.add_argument("--out"); p.add_argument("--draws")
a, _ = p.parse_known_args()
open(a.draws, "wb").write(b"partial")  # a partial draws file the caller must clean up
sys.exit(3)
