"""The 22 queries of TPC-H: they join up to eight tables, and nine of them have queries inside of queries.

    python bench/tpch.py [scale]

The data is made up by this program after the rules of the specification, so that nothing has to be downloaded: the same columns,
numbers of rows, ranges of values and shares of rows, but not the same rows as those of the official program, and comments of other words.
So this is no official result. Scale 1 has 6 million order lines, 1.5 million orders, 800,000 offers of 200,000 parts, 150,000 customers
and 10,000 suppliers. The queries have the values that the specification gives for a check.

"barrow" is bw.sql on open files, and `by` tells who does the work: barrow, both (barrow makes the groups, and DuckDB calculates with
them), or DuckDB on barrow files. "duckdb" is DuckDB on tables of its own, and "parquet" DuckDB on zstd Parquet files. All take 8 threads,
and everything is in memory or in the page cache. The median of nine rounds counts, and the engines take turns. The answers of all three
are compared.
"""

import math
import shutil
import sys
from collections.abc import Iterator
from decimal import Decimal

import common
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
from many import medians

NATIONS = [("ALGERIA", 0), ("ARGENTINA", 1), ("BRAZIL", 1), ("CANADA", 1), ("EGYPT", 4), ("ETHIOPIA", 0), ("FRANCE", 3), ("GERMANY", 3), ("INDIA", 2), ("INDONESIA", 2),
           ("IRAN", 4), ("IRAQ", 4), ("JAPAN", 2), ("JORDAN", 4), ("KENYA", 0), ("MOROCCO", 0), ("MOZAMBIQUE", 0), ("PERU", 1), ("CHINA", 2), ("ROMANIA", 3),
           ("SAUDI ARABIA", 4), ("VIETNAM", 2), ("RUSSIA", 3), ("UNITED KINGDOM", 3), ("UNITED STATES", 1)]
REGIONS = ["AFRICA", "AMERICA", "ASIA", "EUROPE", "MIDDLE EAST"]
COLORS = ("almond antique aquamarine azure beige bisque black blanched blue blush brown burlywood burnished chartreuse chiffon chocolate coral cornflower cornsilk cream cyan "
          "dark deep dim dodger drab firebrick floral forest frosted gainsboro ghost goldenrod green grey honeydew hot indian ivory khaki lace lavender lawn lemon light lime linen "
          "magenta maroon medium metallic midnight mint misty moccasin navajo navy olive orange orchid pale papaya peach peru pink plum powder puff purple red rose rosy royal saddle "
          "salmon sandy seashell sienna sky slate smoke snow spring steel tan thistle tomato turquoise violet wheat white yellow").split()
WORDS = ("the of for with after among above about across along quickly slowly carefully furiously blithely final regular ironic bold even silent express unusual pending special "
         "packages requests accounts deposits foxes ideas theodolites instructions dependencies pinto beans asymptotes platelets sleep nag haggle wake cajole detect boost use are").split()
CONTAINERS = [f"{a} {b}" for a in ("SM", "LG", "MED", "JUMBO", "WRAP") for b in ("CASE", "BOX", "BAG", "JAR", "PKG", "PACK", "CAN", "DRUM")]
TYPES = [f"{a} {b} {c}" for a in ("STANDARD", "SMALL", "MEDIUM", "LARGE", "ECONOMY", "PROMO") for b in ("ANODIZED", "BURNISHED", "PLATED", "POLISHED", "BRUSHED")
         for c in ("TIN", "NICKEL", "BRASS", "STEEL", "COPPER")]

QUERIES = {
    1: """select l_returnflag, l_linestatus, sum(l_quantity) as sum_qty, sum(l_extendedprice) as sum_base_price, sum(l_extendedprice * (1 - l_discount)) as sum_disc_price,
            sum(l_extendedprice * (1 - l_discount) * (1 + l_tax)) as sum_charge, avg(l_quantity) as avg_qty, avg(l_extendedprice) as avg_price, avg(l_discount) as avg_disc,
            count(*) as count_order
          from lineitem where l_shipdate <= date '1998-12-01' - interval 90 day group by l_returnflag, l_linestatus order by l_returnflag, l_linestatus""",
    2: """select s_acctbal, s_name, n_name, p_partkey, p_mfgr, s_address, s_phone, s_comment from part, supplier, partsupp, nation, region
          where p_partkey = ps_partkey and s_suppkey = ps_suppkey and p_size = 15 and p_type like '%BRASS' and s_nationkey = n_nationkey and n_regionkey = r_regionkey
            and r_name = 'EUROPE' and ps_supplycost = (select min(ps_supplycost) from partsupp, supplier, nation, region where p_partkey = ps_partkey and s_suppkey = ps_suppkey
              and s_nationkey = n_nationkey and n_regionkey = r_regionkey and r_name = 'EUROPE')
          order by s_acctbal desc, n_name, s_name, p_partkey limit 100""",
    3: """select l_orderkey, sum(l_extendedprice * (1 - l_discount)) as revenue, o_orderdate, o_shippriority from customer, orders, lineitem
          where c_mktsegment = 'BUILDING' and c_custkey = o_custkey and l_orderkey = o_orderkey and o_orderdate < date '1995-03-15' and l_shipdate > date '1995-03-15'
          group by l_orderkey, o_orderdate, o_shippriority order by revenue desc, o_orderdate limit 10""",
    4: """select o_orderpriority, count(*) as order_count from orders where o_orderdate >= date '1993-07-01' and o_orderdate < date '1993-07-01' + interval 3 month
            and exists (select * from lineitem where l_orderkey = o_orderkey and l_commitdate < l_receiptdate)
          group by o_orderpriority order by o_orderpriority""",
    5: """select n_name, sum(l_extendedprice * (1 - l_discount)) as revenue from customer, orders, lineitem, supplier, nation, region
          where c_custkey = o_custkey and l_orderkey = o_orderkey and l_suppkey = s_suppkey and c_nationkey = s_nationkey and s_nationkey = n_nationkey
            and n_regionkey = r_regionkey and r_name = 'ASIA' and o_orderdate >= date '1994-01-01' and o_orderdate < date '1994-01-01' + interval 1 year
          group by n_name order by revenue desc""",
    6: """select sum(l_extendedprice * l_discount) as revenue from lineitem where l_shipdate >= date '1994-01-01' and l_shipdate < date '1994-01-01' + interval 1 year
            and l_discount between 0.06 - 0.01 and 0.06 + 0.01 and l_quantity < 24""",
    7: """select supp_nation, cust_nation, l_year, sum(volume) as revenue
          from (select n1.n_name as supp_nation, n2.n_name as cust_nation, extract(year from l_shipdate) as l_year, l_extendedprice * (1 - l_discount) as volume
                from supplier, lineitem, orders, customer, nation n1, nation n2
                where s_suppkey = l_suppkey and o_orderkey = l_orderkey and c_custkey = o_custkey and s_nationkey = n1.n_nationkey and c_nationkey = n2.n_nationkey
                  and ((n1.n_name = 'FRANCE' and n2.n_name = 'GERMANY') or (n1.n_name = 'GERMANY' and n2.n_name = 'FRANCE'))
                  and l_shipdate between date '1995-01-01' and date '1996-12-31') as shipping
          group by supp_nation, cust_nation, l_year order by supp_nation, cust_nation, l_year""",
    8: """select o_year, sum(case when nation = 'BRAZIL' then volume else 0 end) / sum(volume) as mkt_share
          from (select extract(year from o_orderdate) as o_year, l_extendedprice * (1 - l_discount) as volume, n2.n_name as nation
                from part, supplier, lineitem, orders, customer, nation n1, nation n2, region
                where p_partkey = l_partkey and s_suppkey = l_suppkey and l_orderkey = o_orderkey and o_custkey = c_custkey and c_nationkey = n1.n_nationkey
                  and n1.n_regionkey = r_regionkey and r_name = 'AMERICA' and s_nationkey = n2.n_nationkey and o_orderdate between date '1995-01-01' and date '1996-12-31'
                  and p_type = 'ECONOMY ANODIZED STEEL') as all_nations
          group by o_year order by o_year""",
    9: """select nation, o_year, sum(amount) as sum_profit
          from (select n_name as nation, extract(year from o_orderdate) as o_year, l_extendedprice * (1 - l_discount) - ps_supplycost * l_quantity as amount
                from part, supplier, lineitem, partsupp, orders, nation
                where s_suppkey = l_suppkey and ps_suppkey = l_suppkey and ps_partkey = l_partkey and p_partkey = l_partkey and o_orderkey = l_orderkey
                  and s_nationkey = n_nationkey and p_name like '%green%') as profit
          group by nation, o_year order by nation, o_year desc""",
    10: """select c_custkey, c_name, sum(l_extendedprice * (1 - l_discount)) as revenue, c_acctbal, n_name, c_address, c_phone, c_comment from customer, orders, lineitem, nation
           where c_custkey = o_custkey and l_orderkey = o_orderkey and o_orderdate >= date '1993-10-01' and o_orderdate < date '1993-10-01' + interval 3 month
             and l_returnflag = 'R' and c_nationkey = n_nationkey
           group by c_custkey, c_name, c_acctbal, c_phone, n_name, c_address, c_comment order by revenue desc limit 20""",
    11: """select ps_partkey, sum(ps_supplycost * ps_availqty) as value from partsupp, supplier, nation
           where ps_suppkey = s_suppkey and s_nationkey = n_nationkey and n_name = 'GERMANY'
           group by ps_partkey having sum(ps_supplycost * ps_availqty) > (select sum(ps_supplycost * ps_availqty) * 0.0001 from partsupp, supplier, nation
             where ps_suppkey = s_suppkey and s_nationkey = n_nationkey and n_name = 'GERMANY')
           order by value desc""",
    12: """select l_shipmode, sum(case when o_orderpriority = '1-URGENT' or o_orderpriority = '2-HIGH' then 1 else 0 end) as high_line_count,
             sum(case when o_orderpriority <> '1-URGENT' and o_orderpriority <> '2-HIGH' then 1 else 0 end) as low_line_count
           from orders, lineitem where o_orderkey = l_orderkey and l_shipmode in ('MAIL', 'SHIP') and l_commitdate < l_receiptdate and l_shipdate < l_commitdate
             and l_receiptdate >= date '1994-01-01' and l_receiptdate < date '1994-01-01' + interval 1 year
           group by l_shipmode order by l_shipmode""",
    13: """select c_count, count(*) as custdist
           from (select c_custkey, count(o_orderkey) as c_count from customer left outer join orders on c_custkey = o_custkey and o_comment not like '%special%requests%'
                 group by c_custkey) as c_orders
           group by c_count order by custdist desc, c_count desc""",
    14: """select 100.00 * sum(case when p_type like 'PROMO%' then l_extendedprice * (1 - l_discount) else 0 end) / sum(l_extendedprice * (1 - l_discount)) as promo_revenue
           from lineitem, part where l_partkey = p_partkey and l_shipdate >= date '1995-09-01' and l_shipdate < date '1995-09-01' + interval 1 month""",
    15: """with revenue as (select l_suppkey as supplier_no, sum(l_extendedprice * (1 - l_discount)) as total_revenue from lineitem
             where l_shipdate >= date '1996-01-01' and l_shipdate < date '1996-01-01' + interval 3 month group by l_suppkey)
           select s_suppkey, s_name, s_address, s_phone, total_revenue from supplier, revenue
           where s_suppkey = supplier_no and total_revenue = (select max(total_revenue) from revenue) order by s_suppkey""",
    16: """select p_brand, p_type, p_size, count(distinct ps_suppkey) as supplier_cnt from partsupp, part
           where p_partkey = ps_partkey and p_brand <> 'Brand#45' and p_type not like 'MEDIUM POLISHED%' and p_size in (49, 14, 23, 45, 19, 3, 36, 9)
             and ps_suppkey not in (select s_suppkey from supplier where s_comment like '%Customer%Complaints%')
           group by p_brand, p_type, p_size order by supplier_cnt desc, p_brand, p_type, p_size""",
    17: """select sum(l_extendedprice) / 7.0 as avg_yearly from lineitem, part where p_partkey = l_partkey and p_brand = 'Brand#23' and p_container = 'MED BOX'
             and l_quantity < (select 0.2 * avg(l_quantity) from lineitem where l_partkey = p_partkey)""",
    18: """select c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice, sum(l_quantity) from customer, orders, lineitem
           where o_orderkey in (select l_orderkey from lineitem group by l_orderkey having sum(l_quantity) > 300) and c_custkey = o_custkey and o_orderkey = l_orderkey
           group by c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice order by o_totalprice desc, o_orderdate limit 100""",
    19: """select sum(l_extendedprice * (1 - l_discount)) as revenue from lineitem, part
           where (p_partkey = l_partkey and p_brand = 'Brand#12' and p_container in ('SM CASE', 'SM BOX', 'SM PACK', 'SM PKG') and l_quantity >= 1 and l_quantity <= 1 + 10
               and p_size between 1 and 5 and l_shipmode in ('AIR', 'AIR REG') and l_shipinstruct = 'DELIVER IN PERSON')
             or (p_partkey = l_partkey and p_brand = 'Brand#23' and p_container in ('MED BAG', 'MED BOX', 'MED PKG', 'MED PACK') and l_quantity >= 10 and l_quantity <= 10 + 10
               and p_size between 1 and 10 and l_shipmode in ('AIR', 'AIR REG') and l_shipinstruct = 'DELIVER IN PERSON')
             or (p_partkey = l_partkey and p_brand = 'Brand#34' and p_container in ('LG CASE', 'LG BOX', 'LG PACK', 'LG PKG') and l_quantity >= 20 and l_quantity <= 20 + 10
               and p_size between 1 and 15 and l_shipmode in ('AIR', 'AIR REG') and l_shipinstruct = 'DELIVER IN PERSON')""",
    20: """select s_name, s_address from supplier, nation
           where s_suppkey in (select ps_suppkey from partsupp where ps_partkey in (select p_partkey from part where p_name like 'forest%')
               and ps_availqty > (select 0.5 * sum(l_quantity) from lineitem where l_partkey = ps_partkey and l_suppkey = ps_suppkey
                 and l_shipdate >= date '1994-01-01' and l_shipdate < date '1994-01-01' + interval 1 year))
             and s_nationkey = n_nationkey and n_name = 'CANADA' order by s_name""",
    21: """select s_name, count(*) as numwait from supplier, lineitem l1, orders, nation
           where s_suppkey = l1.l_suppkey and o_orderkey = l1.l_orderkey and o_orderstatus = 'F' and l1.l_receiptdate > l1.l_commitdate
             and exists (select * from lineitem l2 where l2.l_orderkey = l1.l_orderkey and l2.l_suppkey <> l1.l_suppkey)
             and not exists (select * from lineitem l3 where l3.l_orderkey = l1.l_orderkey and l3.l_suppkey <> l1.l_suppkey and l3.l_receiptdate > l3.l_commitdate)
             and s_nationkey = n_nationkey and n_name = 'SAUDI ARABIA'
           group by s_name order by numwait desc, s_name limit 100""",
    22: """select cntrycode, count(*) as numcust, sum(c_acctbal) as totacctbal
           from (select substring(c_phone from 1 for 2) as cntrycode, c_acctbal from customer
                 where substring(c_phone from 1 for 2) in ('13', '31', '23', '29', '30', '18', '17')
                   and c_acctbal > (select avg(c_acctbal) from customer where c_acctbal > 0.00 and substring(c_phone from 1 for 2) in ('13', '31', '23', '29', '30', '18', '17'))
                   and not exists (select * from orders where o_custkey = c_custkey)) as custsale
           group by cntrycode order by cntrycode""",
}


def choose(rng, values: list[str], n: int) -> pa.Array:
    return pa.array(values).take(pa.array(rng.integers(0, len(values), n)))


def small(x) -> pa.Array:
    return pa.array(np.asarray(x).astype("int32"))


def money(cents) -> pa.Array:
    """Hundredths as DECIMAL(15, 2)."""
    cents = np.asarray(cents).astype("int64")
    return pa.Array.from_buffers(pa.decimal128(15, 2), len(cents), [None, pa.py_buffer(np.column_stack([cents, cents >> 63]).tobytes())])


def day(x) -> pa.Array:
    return pa.array(np.asarray(x).astype("int32"), pa.int32()).cast(pa.date32())


def numbered(prefix: str, numbers: np.ndarray) -> pa.Array:
    return pa.array([f"{prefix}{k:09}" for k in numbers.tolist()])


def text(rng, n: int, words: int) -> pa.Array:
    """Comments of up to so many words."""
    pool = [" ".join(WORDS[k] for k in row[:m]) for row, m in zip(rng.integers(0, len(WORDS), (50_000, words)).tolist(), rng.integers(2, words + 1, 50_000).tolist())]
    return choose(rng, pool, n)


def contact(rng, n: int, letter: str) -> dict[str, pa.Array]:
    nation = rng.integers(0, 25, n)
    a, b, c = (rng.integers(low, high, n).tolist() for low, high in ((100, 1000), (100, 1000), (1000, 10000)))
    return {f"{letter}_address": pa.array([f"{x:x}" for x in rng.integers(1 << 40, 1 << 62, n).tolist()]), f"{letter}_nationkey": small(nation),
            f"{letter}_phone": pa.array([f"{10 + k}-{x}-{y}-{z}" for k, x, y, z in zip(nation.tolist(), a, b, c)]), f"{letter}_acctbal": money(rng.integers(-99_999, 1_000_000, n))}


def tables(scale: float) -> Iterator[tuple[str, pa.Table]]:
    """One after the other, so that only one is in memory."""
    rng = np.random.default_rng(1)
    customers, suppliers, parts, orders = (int(n * scale) for n in (150_000, 10_000, 200_000, 1_500_000))
    yield "region", pa.table({"r_regionkey": small(range(5)), "r_name": pa.array(REGIONS), "r_comment": text(rng, 5, 12)})
    yield "nation", pa.table({"n_nationkey": small(range(25)), "n_name": pa.array([a for a, _ in NATIONS]), "n_regionkey": small([b for _, b in NATIONS]), "n_comment": text(rng, 25, 12)})

    def supplier_of(part, i):
        """Each part has four suppliers, and the order lines name one of them."""
        return (part + i * (suppliers // 4 + (part - 1) // suppliers)) % suppliers + 1

    def price(part):
        return 90000 + part // 10 % 20001 + 100 * (part % 1000)

    ids = np.arange(1, suppliers + 1)
    comments = text(rng, suppliers, 12).to_pylist()
    for k in rng.choice(suppliers, max(2, suppliers // 1000), replace=False).tolist():         # 5 of 10,000 have complaints, and as many have recommendations
        comments[k] = f"{comments[k][:20]} Customer {WORDS[k % len(WORDS)]} {'Complaints' if k % 2 else 'Recommends'}"
    yield "supplier", pa.table({"s_suppkey": small(ids), "s_name": numbered("Supplier#", ids), **contact(rng, suppliers, "s"), "s_comment": pa.array(comments)})
    ids = np.arange(1, customers + 1)
    yield "customer", pa.table({"c_custkey": small(ids), "c_name": numbered("Customer#", ids), **contact(rng, customers, "c"),
                                "c_mktsegment": choose(rng, ["AUTOMOBILE", "BUILDING", "FURNITURE", "MACHINERY", "HOUSEHOLD"], customers), "c_comment": text(rng, customers, 14)})
    ids = np.arange(1, parts + 1)
    mfgr, brand = rng.integers(1, 6, parts), rng.integers(1, 6, parts)
    yield "part", pa.table({"p_partkey": small(ids), "p_name": pa.array([" ".join(COLORS[k] for k in row) for row in rng.integers(0, len(COLORS), (parts, 5)).tolist()]),
                            "p_mfgr": pa.array([f"Manufacturer#{m}" for m in mfgr.tolist()]), "p_brand": pa.array([f"Brand#{m}{b}" for m, b in zip(mfgr.tolist(), brand.tolist())]),
                            "p_type": choose(rng, TYPES, parts), "p_size": small(rng.integers(1, 51, parts)), "p_container": choose(rng, CONTAINERS, parts),
                            "p_retailprice": money(price(ids)), "p_comment": text(rng, parts, 4)})
    part = np.repeat(ids, 4)
    yield "partsupp", pa.table({"ps_partkey": small(part), "ps_suppkey": small(supplier_of(part, np.tile(np.arange(4), parts))), "ps_availqty": small(rng.integers(1, 10_000, 4 * parts)),
                                "ps_supplycost": money(rng.integers(100, 100_001, 4 * parts)), "ps_comment": text(rng, 4 * parts, 25)})

    begin, end, now = (int(np.datetime64(d).astype("datetime64[D]").astype(int)) for d in ("1992-01-01", "1998-08-02", "1995-06-17"))
    lines = rng.integers(1, 8, orders)
    order = np.repeat(np.arange(orders, dtype="int32"), lines)
    first, n = np.cumsum(lines) - lines, len(order)
    key = np.arange(orders) // 8 * 32 + np.arange(orders) % 8 + 1           # eight of 32 numbers are used
    date = rng.integers(begin, end + 1, orders).astype("int32")
    partkey, quantity = rng.integers(1, parts + 1, n), rng.integers(1, 51, n)
    extended, discount, tax = quantity * price(partkey), rng.integers(0, 11, n), rng.integers(0, 9, n)
    shipped = date[order] + rng.integers(1, 122, n, dtype="int32")
    received, is_open = shipped + rng.integers(1, 31, n, dtype="int32"), shipped > now
    many_open = np.add.reduceat(is_open, first, dtype="int64")
    buyer = rng.integers(0, customers // 3, orders) * 3 + rng.integers(1, 3, orders)            # every third customer has no orders
    yield "orders", pa.table({
        "o_orderkey": small(key), "o_custkey": small(buyer), "o_orderstatus": pa.array(["F", "O", "P"]).take(pa.array(np.where(many_open == 0, 0, np.where(many_open == lines, 1, 2)))),
        "o_totalprice": money(np.add.reduceat(extended * (100 - discount) * (100 + tax) // 10_000, first)), "o_orderdate": day(date),
        "o_orderpriority": choose(rng, ["1-URGENT", "2-HIGH", "3-MEDIUM", "4-NOT SPECIFIED", "5-LOW"], orders), "o_clerk": numbered("Clerk#", rng.integers(1, max(2, int(1000 * scale)), orders)),
        "o_shippriority": small(np.zeros(orders)), "o_comment": text(rng, orders, 9)})
    del buyer, many_open
    yield "lineitem", pa.table({
        "l_orderkey": small(key[order]), "l_partkey": small(partkey), "l_suppkey": small(supplier_of(partkey, rng.integers(0, 4, n))), "l_linenumber": small(np.arange(n) - first[order] + 1),
        "l_quantity": money(quantity * 100), "l_extendedprice": money(extended), "l_discount": money(discount), "l_tax": money(tax),
        "l_returnflag": pa.array(["N", "R", "A"]).take(pa.array(np.where(received > now, 0, rng.integers(1, 3, n)))), "l_linestatus": pa.array(["F", "O"]).take(pa.array(is_open.astype("int8"))),
        "l_shipdate": day(shipped), "l_commitdate": day(date[order] + rng.integers(30, 91, n, dtype="int32")), "l_receiptdate": day(received),
        "l_shipinstruct": choose(rng, ["DELIVER IN PERSON", "COLLECT COD", "NONE", "TAKE BACK RETURN"], n),
        "l_shipmode": choose(rng, ["REG AIR", "AIR", "RAIL", "SHIP", "TRUCK", "MAIL", "FOB"], n), "l_comment": text(rng, n, 5)})


def same(a: list[tuple], b: list[tuple]) -> bool:
    """Averages and quotients may differ in the last digits."""
    def equal(x, y):
        return x == y or isinstance(x, (float, Decimal)) and math.isclose(x, y, rel_tol=1e-12)
    return len(a) == len(b) and all(all(map(equal, p, q)) for p, q in zip(a, b))


def main() -> None:
    import duckdb

    import barrow as bw
    scale = float(sys.argv[1]) if len(sys.argv) > 1 else 1
    out = common.OUT / "tpch"
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir()
    con, files, sizes = duckdb.connect(), {}, []
    con.execute("SET threads = 8; SET parquet_metadata_cache = true; CREATE SCHEMA parquet")
    for name, table in tables(scale):
        bw.write_table(table, out / f"{name}.brw")
        pq.write_table(table, out / f"{name}.parquet", compression="zstd", row_group_size=122_880)
        rows = table.num_rows
        del table
        con.execute(f"CREATE TABLE {name} AS FROM '{out}/{name}.parquet'; CREATE VIEW parquet.{name} AS FROM '{out}/{name}.parquet'")
        files[name] = bw.open(out / f"{name}.brw")
        sizes.append({"table": name, "rows": rows, **{f"mb_{kind}": round((out / f"{name}.{kind}").stat().st_size / 1e6, 2) for kind in ("brw", "parquet")}})
        print(sizes[-1], flush=True)
    on_parquet = con.cursor()
    on_parquet.execute("USE parquet")
    times, totals = [], []
    for number, query in QUERIES.items():
        who = bw.explain(query, files)
        run = {"barrow": lambda: bw.sql(query, files, threads=8), "duckdb": lambda: con.sql(query).to_arrow_table(), "parquet": lambda: on_parquet.sql(query).to_arrow_table()}
        answers = [[tuple(row.values()) for row in f().to_pylist()] for f in run.values()]
        assert same(answers[0], answers[1]) and same(answers[0], answers[2]), number
        times.append({"query": number, "by": "barrow" if who.startswith("barrow answers") else "both" if who.startswith("barrow") else "duckdb", "rows": len(answers[0]), **medians(run)})
        print(times[-1], flush=True)
    for by in ("barrow", "duckdb"):
        some = [t for t in times if (t["by"] == "duckdb") == (by == "duckdb")]
        totals.append({"all_by": by, "queries": len(some), **{way: round(sum(t[way] for t in some), 1) for way in run}})
        print(totals[-1])
    common.save("tpch" if scale == 1 else f"tpch_{scale:g}", sizes + times + totals)
    shutil.rmtree(out)


if __name__ == "__main__":
    main()
