"""Builds the app's sample datasets in frontend/static/samples/.

Usage: python scripts/make_samples.py <folder holding the raw public downloads>

Real logs are reduced to customer_id,transaction_date[,amount], one row per purchase, with customers
renumbered. The made-up shops are drawn from the Pareto/NBD model itself with fixed seeds.
"""
import sys
import zipfile
from pathlib import Path

import numpy as np
import pandas as pd

raw = Path(sys.argv[1])
out = Path(__file__).resolve().parent.parent / "frontend" / "static" / "samples"
out.mkdir(parents=True, exist_ok=True)


def write(name, df):
    df = df.copy()
    df["transaction_date"] = pd.to_datetime(df["transaction_date"]).dt.strftime("%Y-%m-%d")
    df = df.sort_values(["customer_id", "transaction_date"], kind="stable")
    df["customer_id"] = pd.factorize(df["customer_id"])[0] + 1
    cols = ["customer_id", "transaction_date"] + (["amount"] if "amount" in df else [])
    df[cols].to_csv(out / f"{name}.csv", index=False, float_format="%.2f", lineterminator="\n")
    print(f"{name:20s} rows={len(df):>7,d} customers={df.customer_id.nunique():>7,d}")


# CDNOW, full cohort (master file: customer, date, quantity, amount)
with zipfile.ZipFile(raw / "CDNOW_master.zip") as z, z.open("CDNOW_master.txt") as f:
    m = pd.read_csv(f, sep=r"\s+", names=["customer_id", "transaction_date", "qty", "amount"])
m["transaction_date"] = pd.to_datetime(m["transaction_date"].astype(str), format="%Y%m%d")
write("cdnow_full", m[m["amount"] > 0])

# Grocery log from the BTYDplus R package (no amounts)
g = pd.read_csv(raw / "groceryElog.csv")
write("grocery", g.rename(columns={"cust": "customer_id", "date": "transaction_date"}))

# UCI Online Retail II: one row per invoice, cancellations and returns left out
r = pd.read_csv(raw / "online_retail_II.csv", encoding="ISO-8859-1",
                usecols=["Invoice", "InvoiceDate", "Customer ID", "Quantity", "Price"])
r = r.dropna(subset=["Customer ID"])
r = r[~r["Invoice"].astype(str).str.startswith("C") & (r["Quantity"] > 0) & (r["Price"] > 0)]
r = r.assign(amount=r["Quantity"] * r["Price"],
             transaction_date=pd.to_datetime(r["InvoiceDate"]).dt.normalize())
r = r.groupby(["Customer ID", "Invoice", "transaction_date"], as_index=False)["amount"].sum()
write("online_retail", r.rename(columns={"Customer ID": "customer_id"}))

# Olist: one row per order, amount = what was paid
orders = pd.read_csv(raw / "olist" / "olist_orders_dataset.csv")
people = pd.read_csv(raw / "olist" / "olist_customers_dataset.csv",
                     usecols=["customer_id", "customer_unique_id"])
paid = (pd.read_csv(raw / "olist" / "olist_order_payments_dataset.csv")
        .groupby("order_id")["payment_value"].sum())
orders = orders[~orders["order_status"].isin(["canceled", "unavailable"])].merge(people, on="customer_id")
orders["amount"] = orders["order_id"].map(paid)
orders = orders[orders["amount"] > 0]
write("marketplace", pd.DataFrame({"customer_id": orders["customer_unique_id"],
                                   "transaction_date": orders["order_purchase_timestamp"],
                                   "amount": orders["amount"]}))


def made_up(name, seed, n, r_, alpha, s, beta, spend, weeks=104, start="2023-01-02"):
    """Pareto/NBD purchases: each customer has a weekly buying rate, a dropout rate and a usual spend."""
    rng = np.random.default_rng(seed)
    rows = []
    for c in range(n):
        joined = rng.uniform(0, 13)
        rate = rng.gamma(r_, 1 / alpha)
        leaves = joined + rng.exponential(1 / max(rng.gamma(s, 1 / beta), 1e-9))
        usual = rng.lognormal(np.log(spend), 0.5)
        t = joined
        while t < min(leaves, weeks):
            day = pd.Timestamp(start) + pd.Timedelta(days=int(t * 7))
            rows.append((c, day, usual * rng.lognormal(0, 0.25)))
            t += rng.exponential(1 / max(rate, 1e-9))
    write(name, pd.DataFrame(rows, columns=["customer_id", "transaction_date", "amount"]))


made_up("coffee_shop", 1, 800, r_=1.6, alpha=2.5, s=0.8, beta=30, spend=6)
made_up("subscription_box", 2, 1500, r_=3.0, alpha=14, s=1.2, beta=18, spend=29)
made_up("wholesale", 3, 300, r_=2.0, alpha=6, s=0.6, beta=60, spend=1800)
made_up("online_boutique", 4, 3000, r_=0.6, alpha=8, s=0.7, beta=12, spend=64)
