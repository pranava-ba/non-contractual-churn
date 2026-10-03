import argparse

p = argparse.ArgumentParser()
p.add_argument("--cohort"); p.add_argument("--out"); p.add_argument("--draws")
a, _ = p.parse_known_args()
open(a.draws, "wb").write(b"partial")
open(a.out, "w").write("this is not json")
