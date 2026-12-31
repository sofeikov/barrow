"""The Star Schema Benchmark: 13 queries that join a table of order lines with up to four others.

    python bench/ssb.py [scale]

O'Neil, O'Neil and Chen made it from TPC-H. The data here is made up by this program after their description, so that nothing has
to be downloaded: the same columns, values and shares of rows, but not the same rows as those of their generator. Scale 1 has 6 million
order lines, 30,000 customers, 2,000 suppliers, 200,000 parts and 2,556 days.

"barrow" is bw.sql on open files. "duckdb" is DuckDB on tables of its own, and "parquet" DuckDB on zstd Parquet files. All take
8 threads, and everything is in memory or in the page cache. The median of nine rounds counts, and the engines take turns. The
answers of all three are compared.
"""

import math
import sys
import time

import common
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
from many import medians

NATIONS = {"AFRICA": ["ALGERIA", "ETHIOPIA", "KENYA", "MOROCCO", "MOZAMBIQUE"], "AMERICA": ["ARGENTINA", "BRAZIL", "CANADA", "PERU", "UNITED STATES"],
           "ASIA": ["CHINA", "INDIA", "INDONESIA", "JAPAN", "VIETNAM"], "EUROPE": ["FRANCE", "GERMANY", "ROMANIA", "RUSSIA", "UNITED KINGDOM"],
           "MIDDLE EAST": ["EGYPT", "IRAN", "IRAQ", "JORDAN", "SAUDI ARABIA"]}
COLORS = ("almond antique aquamarine azure beige bisque black blanched blue blush brown burlywood chartreuse chocolate coral cornflower cream cyan dark "
          "deep dim dodger drab firebrick floral forest frosted gainsboro ghost goldenrod green grey honeydew hot indian ivory khaki lace lavender").split()

QUERIES = {
    "1.1": "select sum(lo_extendedprice * lo_discount) as revenue from lineorder, date where lo_orderdate = d_datekey and d_year = 1993 "
           "and lo_discount between 1 and 3 and lo_quantity < 25",
    "1.2": "select sum(lo_extendedprice * lo_discount) as revenue from lineorder, date where lo_orderdate = d_datekey and d_yearmonthnum = 199401 "
           "and lo_discount between 4 and 6 and lo_quantity between 26 and 35",
    "1.3": "select sum(lo_extendedprice * lo_discount) as revenue from lineorder, date where lo_orderdate = d_datekey and d_weeknuminyear = 6 "
           "and d_year = 1994 and lo_discount between 5 and 7 and lo_quantity between 26 and 35",
    "2.1": "select sum(lo_revenue), d_year, p_brand1 from lineorder, date, part, supplier where lo_orderdate = d_datekey and lo_partkey = p_partkey "
           "and lo_suppkey = s_suppkey and p_category = 'MFGR#12' and s_region = 'AMERICA' group by d_year, p_brand1 order by d_year, p_brand1",
    "2.2": "select sum(lo_revenue), d_year, p_brand1 from lineorder, date, part, supplier where lo_orderdate = d_datekey and lo_partkey = p_partkey "
           "and lo_suppkey = s_suppkey and p_brand1 between 'MFGR#2221' and 'MFGR#2228' and s_region = 'ASIA' group by d_year, p_brand1 order by d_year, p_brand1",
    "2.3": "select sum(lo_revenue), d_year, p_brand1 from lineorder, date, part, supplier where lo_orderdate = d_datekey and lo_partkey = p_partkey "
           "and lo_suppkey = s_suppkey and p_brand1 = 'MFGR#2239' and s_region = 'EUROPE' group by d_year, p_brand1 order by d_year, p_brand1",
    "3.1": "select c_nation, s_nation, d_year, sum(lo_revenue) as revenue from customer, lineorder, supplier, date where lo_custkey = c_custkey "
           "and lo_suppkey = s_suppkey and lo_orderdate = d_datekey and c_region = 'ASIA' and s_region = 'ASIA' and d_year >= 1992 and d_year <= 1997 "
           "group by c_nation, s_nation, d_year order by d_year asc, revenue desc",
    "3.2": "select c_city, s_city, d_year, sum(lo_revenue) as revenue from customer, lineorder, supplier, date where lo_custkey = c_custkey "
           "and lo_suppkey = s_suppkey and lo_orderdate = d_datekey and c_nation = 'UNITED STATES' and s_nation = 'UNITED STATES' and d_year >= 1992 "
           "and d_year <= 1997 group by c_city, s_city, d_year order by d_year asc, revenue desc",
    "3.3": "select c_city, s_city, d_year, sum(lo_revenue) as revenue from customer, lineorder, supplier, date where lo_custkey = c_custkey "
           "and lo_suppkey = s_suppkey and lo_orderdate = d_datekey and (c_city = 'UNITED KI1' or c_city = 'UNITED KI5') "
           "and (s_city = 'UNITED KI1' or s_city = 'UNITED KI5') and d_year >= 1992 and d_year <= 1997 "
           "group by c_city, s_city, d_year order by d_year asc, revenue desc",
    "3.4": "select c_city, s_city, d_year, sum(lo_revenue) as revenue from customer, lineorder, supplier, date where lo_custkey = c_custkey "
           "and lo_suppkey = s_suppkey and lo_orderdate = d_datekey and (c_city = 'UNITED KI1' or c_city = 'UNITED KI5') "
           "and (s_city = 'UNITED KI1' or s_city = 'UNITED KI5') and d_yearmonth = 'Dec1997' "
           "group by c_city, s_city, d_year order by d_year asc, revenue desc",
    "4.1": "select d_year, c_nation, sum(lo_revenue - lo_supplycost) as profit from date, customer, supplier, part, lineorder where lo_custkey = c_custkey "
           "and lo_suppkey = s_suppkey and lo_partkey = p_partkey and lo_orderdate = d_datekey and c_region = 'AMERICA' and s_region = 'AMERICA' "
           "and (p_mfgr = 'MFGR#1' or p_mfgr = 'MFGR#2') group by d_year, c_nation order by d_year, c_nation",
    "4.2": "select d_year, s_nation, p_category, sum(lo_revenue - lo_supplycost) as profit from date, customer, supplier, part, lineorder "
           "where lo_custkey = c_custkey and lo_suppkey = s_suppkey and lo_partkey = p_partkey and lo_orderdate = d_datekey and c_region = 'AMERICA' "
           "and s_region = 'AMERICA' and (d_year = 1997 or d_year = 1998) and (p_mfgr = 'MFGR#1' or p_mfgr = 'MFGR#2') "
           "group by d_year, s_nation, p_category order by d_year, s_nation, p_category",
    "4.3": "select d_year, s_city, p_brand1, sum(lo_revenue - lo_supplycost) as profit from date, customer, supplier, part, lineorder "
           "where lo_custkey = c_custkey and lo_suppkey = s_suppkey and lo_partkey = p_partkey and lo_orderdate = d_datekey and s_nation = 'UNITED STATES' "
           "and (d_year = 1997 or d_year = 1998) and p_category = 'MFGR#14' group by d_year, s_city, p_brand1 order by d_year, s_city, p_brand1",
}


def choose(rng, values: list[str], n: int) -> pa.Array:
    return pa.array(values).take(pa.array(rng.integers(0, len(values), n)))


def numbered(prefix: str, numbers: np.ndarray) -> pa.Array:
    return pa.array([f"{prefix}{k:09}" for k in numbers.tolist()])


def places(rng, n: int, letter: str) -> dict[str, pa.Array]:
    """City, nation and region. A city is the first nine letters of its nation and a digit."""
    nations = [(nation, region) for region, some in NATIONS.items() for nation in some]
    nation, digit = rng.integers(0, 25, n), rng.integers(0, 10, n)
    cities = pa.array([f"{name[:9]:<9}{k}" for name, _ in nations for k in range(10)])
    phone = [f"{10 + c}-{a}-{b}-{d}" for c, a, b, d in zip(nation.tolist(), rng.integers(100, 1000, n).tolist(), rng.integers(100, 1000, n).tolist(), rng.integers(1000, 10000, n).tolist())]
    return {f"{letter}_address": pa.array([f"{a:x}" for a in rng.integers(1 << 40, 1 << 60, n).tolist()]), f"{letter}_city": cities.take(pa.array(nation * 10 + digit)),
            f"{letter}_nation": pa.array([a for a, _ in nations]).take(pa.array(nation)), f"{letter}_region": pa.array([b for _, b in nations]).take(pa.array(nation)),
            f"{letter}_phone": pa.array(phone)}


def dates() -> pa.Table:
    day = np.arange(np.datetime64("1992-01-01"), np.datetime64("1998-12-31"))
    months = day.astype("datetime64[M]")
    year, month = months.astype("datetime64[Y]").astype(int) + 1970, months.astype(int) % 12 + 1
    of_month, of_year = (day - months).astype(int) + 1, (day - day.astype("datetime64[Y]")).astype(int) + 1
    of_week = (day.astype(int) + 3) % 7 + 1
    names, days = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"], ["Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"]
    return pa.table({"d_datekey": pa.array(year * 10000 + month * 100 + of_month, pa.int32()), "d_date": pa.array([str(d) for d in day]), "d_dayofweek": pa.array([days[k - 1] for k in of_week]),
                     "d_month": pa.array([names[m - 1] for m in month]), "d_year": pa.array(year, pa.int32()), "d_yearmonthnum": pa.array(year * 100 + month, pa.int32()),
                     "d_yearmonth": pa.array([f"{names[m - 1]}{y}" for m, y in zip(month, year)]), "d_daynuminweek": pa.array(of_week, pa.int32()), "d_daynuminmonth": pa.array(of_month, pa.int32()),
                     "d_daynuminyear": pa.array(of_year, pa.int32()), "d_monthnuminyear": pa.array(month, pa.int32()), "d_weeknuminyear": pa.array((of_year - 1) // 7 + 1, pa.int32()),
                     "d_weekdayfl": pa.array(of_week <= 5), "d_holidayfl": pa.array(of_year == 1)})


def tables(scale: float) -> dict[str, pa.Table]:
    rng = np.random.default_rng(1)
    customers, suppliers, parts, lines = int(30_000 * scale), int(2_000 * scale), int(200_000 * (1 + max(0, math.floor(math.log2(scale))))), int(6_000_000 * scale)
    days = dates()
    ids = np.arange(1, max(customers, suppliers, parts) + 1)
    customer = {"c_custkey": pa.array(ids[:customers], pa.int32()), "c_name": numbered("Customer#", ids[:customers]), **places(rng, customers, "c"),
                "c_mktsegment": choose(rng, ["AUTOMOBILE", "BUILDING", "FURNITURE", "MACHINERY", "HOUSEHOLD"], customers)}
    supplier = {"s_suppkey": pa.array(ids[:suppliers], pa.int32()), "s_name": numbered("Supplier#", ids[:suppliers]), **places(rng, suppliers, "s")}
    mfgr, category, brand = rng.integers(1, 6, parts), rng.integers(1, 6, parts), rng.integers(1, 41, parts)
    part = {"p_partkey": pa.array(ids[:parts], pa.int32()), "p_name": pa.array([f"{COLORS[a]} {COLORS[b]}" for a, b in rng.integers(0, len(COLORS), (parts, 2)).tolist()]),
            "p_mfgr": pa.array([f"MFGR#{m}" for m in mfgr]), "p_category": pa.array([f"MFGR#{m}{c}" for m, c in zip(mfgr, category)]),
            "p_brand1": pa.array([f"MFGR#{m}{c}{b:02}" for m, c, b in zip(mfgr, category, brand)]), "p_color": choose(rng, COLORS, parts),
            "p_type": choose(rng, [f"{a} {b} {c}" for a in ("STANDARD", "SMALL", "MEDIUM", "LARGE", "ECONOMY", "PROMO") for b in ("ANODIZED", "BURNISHED", "PLATED", "POLISHED", "BRUSHED")
                                   for c in ("TIN", "NICKEL", "BRASS", "STEEL", "COPPER")], parts),
            "p_size": pa.array(rng.integers(1, 51, parts), pa.int32()),
            "p_container": choose(rng, [f"{a} {b}" for a in ("SM", "LG", "MED", "JUMBO", "WRAP") for b in ("CASE", "BOX", "BAG", "JAR", "PKG", "PACK", "CAN", "DRUM")], parts)}

    def small(x) -> pa.Array:
        return pa.array(np.asarray(x).astype("int32"))

    in_order = rng.integers(1, 8, lines // 4 + 10)                                      # an order has 1 to 7 lines, 4 on average
    order = np.repeat(np.arange(len(in_order), dtype="int32"), in_order)[:lines]
    lines = len(order)
    first = np.flatnonzero(np.diff(order, prepend=-1))
    of_order = rng.integers(0, 2406, len(in_order), dtype="int32")[order]               # the last orders are from August 1998
    keys = days["d_datekey"].to_numpy()
    partkey, quantity, discount = (rng.integers(a, b, lines, dtype="int32") for a, b in ((1, parts + 1), (1, 51), (0, 11)))
    price = 90000 + partkey // 10 % 20001 + 100 * (partkey % 1000)
    extended = quantity * price
    revenue = (extended.astype("int64") * (100 - discount) // 100).astype("int32")
    line = {"lo_orderkey": small(order + 1), "lo_linenumber": small(np.arange(lines) - np.repeat(first, np.diff(first, append=lines)) + 1),
            "lo_custkey": small(rng.integers(1, customers + 1, len(in_order))[order]), "lo_partkey": pa.array(partkey), "lo_suppkey": small(rng.integers(1, suppliers + 1, lines)),
            "lo_orderdate": pa.array(keys[of_order]), "lo_orderpriority": choose(rng, ["1-URGENT", "2-HIGH", "3-MEDIUM", "4-NOT SPECIFIED", "5-LOW"], len(in_order)).take(pa.array(order)),
            "lo_shippriority": pa.array(np.zeros(lines, "int32")), "lo_quantity": pa.array(quantity), "lo_extendedprice": pa.array(extended),
            "lo_ordtotalprice": small(np.minimum(np.add.reduceat(revenue.astype("int64"), first), 2**31 - 1)[order]), "lo_discount": pa.array(discount), "lo_revenue": pa.array(revenue),
            "lo_supplycost": small(price * 6 // 10), "lo_tax": pa.array(rng.integers(0, 9, lines, dtype="int32")), "lo_commitdate": pa.array(keys[of_order + rng.integers(30, 91, lines, dtype="int32")]),
            "lo_shipmode": choose(rng, ["REG AIR", "AIR", "RAIL", "SHIP", "TRUCK", "MAIL", "FOB"], lines)}
    return {"date": days, "customer": pa.table(customer), "supplier": pa.table(supplier), "part": pa.table(part), "lineorder": pa.table(line)}


def plain(table: pa.Table) -> list[tuple]:
    return [tuple(int(v) if hasattr(v, "is_integer") else v for v in row.values()) for row in table.to_pylist()]


def main() -> None:
    import duckdb

    import barrow as bw
    scale = float(sys.argv[1]) if len(sys.argv) > 1 else 1
    with common.scratch() as folder:
        con, files, sizes, start = duckdb.connect(), {}, {}, time.perf_counter()
        con.execute("SET threads = 8; SET parquet_metadata_cache = true")
        for name, table in tables(scale).items():
            bw.write_table(table, folder / f"{name}.brw")
            pq.write_table(table, folder / f"{name}.parquet", compression="zstd", row_group_size=122_880)
            con.execute(f"CREATE TABLE {name} AS SELECT * FROM table")
            files[name] = bw.open(folder / f"{name}.brw")
            sizes[name] = {"rows": table.num_rows, **{kind: round((folder / f"{name}.{kind}").stat().st_size / 1e6, 2) for kind in ("brw", "parquet")}}
        con.execute("CREATE SCHEMA parquet")
        for name in files:
            con.execute(f"CREATE VIEW parquet.{name} AS SELECT * FROM '{folder}/{name}.parquet'")
        print(f"{time.perf_counter() - start:.0f} s to make the tables: {sizes}", flush=True)
        times = {}
        for name, text in QUERIES.items():
            of_parquet = text.split(" from ")[0] + " from " + ", ".join(f"parquet.{t} {t}" for t in text.split(" from ")[1].split(" where ")[0].split(", ")) + " where " + text.split(" where ")[1]
            ways = {"barrow": lambda: bw.sql(text, files, threads=8), "duckdb": lambda: con.sql(text).to_arrow_table(), "parquet": lambda: con.sql(of_parquet).to_arrow_table()}
            answers = [plain(f()) for f in ways.values()]
            assert answers[0] == answers[1] == answers[2], name
            times[name] = {"by": bw.explain(text, files), "rows": len(answers[0]), **medians(ways)}
            print(name, times[name], flush=True)
        total = {way: round(sum(t[way] for t in times.values()), 1) for way in ("barrow", "duckdb", "parquet")}
        print(total)
        common.save("ssb", {"scale": scale, "tables": sizes, "queries": times, "total": total})


if __name__ == "__main__":
    main()
