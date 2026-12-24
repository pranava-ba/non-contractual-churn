import argparse, json

p = argparse.ArgumentParser()
p.add_argument("--cohort"); p.add_argument("--out"); p.add_argument("--draws")
a, _ = p.parse_known_args()
open(a.draws, "wb").write(b"partial")
# A sampler that "succeeds" but returns parameters no model can use.
open(a.out, "w").write(json.dumps({"r": -0.7, "alpha": 11.0, "s": 0.6, "beta": 13.0}))
