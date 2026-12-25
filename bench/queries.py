"""The queries, each as SQL (for DuckDB and polars) and as a barrow call.

`{t}` stands for the table. ClickBench queries keep their official numbers, counted from 0; Q6-like and
the taxi and sensor queries are ours. A query that barrow cannot express is not in the list: see
SKIPPED."""

import datetime as dt
from dataclasses import dataclass
from typing import Callable

import barrow as bw
from barrow import col


@dataclass
class Query:
    name: str
    data: str
    sql: str
    run: Callable          # (file, dims, threads, **switches) -> pyarrow Table
    what: str
    ordered: bool = False  # the result has a full order, so rows are compared one by one


def q(name, data, sql, what, *, select=(), dims=None, ordered=False, **kw):
    def run(f, dim_files, threads, **switches):
        args = dict(kw)
        if dims:
            args["join"] = dims(dim_files)
        return f.query(select=list(select), threads=threads, **args, **switches)
    return Query(name, data, sql, run, what, ordered)


D = dt.date
_counter = (col("CounterID") == 62) & col("EventDate").between(D(2013, 7, 1), D(2013, 7, 31))
QUERIES = [
    q("cb01", "hits", "SELECT count(*) FROM {t} WHERE AdvEngineID <> 0", "rare value, count",
      select=[bw.count()], where=col("AdvEngineID") != 0),
    q("cb02", "hits", "SELECT sum(AdvEngineID), count(*), avg(ResolutionWidth) FROM {t}", "sums of small integers",
      select=[bw.sum("AdvEngineID"), bw.count(), bw.avg("ResolutionWidth")]),
    q("cb03", "hits", "SELECT avg(UserID) FROM {t}", "average of 64-bit ids", select=[bw.avg("UserID")]),
    q("cb06", "hits", "SELECT min(EventDate), max(EventDate) FROM {t}", "answered by zone maps",
      select=[bw.min("EventDate"), bw.max("EventDate")]),
    q("cb07", "hits", "SELECT AdvEngineID, count(*) c FROM {t} WHERE AdvEngineID <> 0 GROUP BY AdvEngineID ORDER BY c DESC", "small group-by",
      select=[bw.count()], where=col("AdvEngineID") != 0, group_by=["AdvEngineID"], order_by=0, descending=True),
    q("cb12", "hits", "SELECT SearchPhrase, count(*) c FROM {t} WHERE SearchPhrase <> '' GROUP BY SearchPhrase ORDER BY c DESC LIMIT 10", "group by string",
      select=[bw.count()], where=col("SearchPhrase") != "", group_by=["SearchPhrase"], order_by=0, descending=True, limit=10),
    q("cb14", "hits", "SELECT SearchEngineID, SearchPhrase, count(*) c FROM {t} WHERE SearchPhrase <> '' GROUP BY SearchEngineID, SearchPhrase ORDER BY c DESC LIMIT 10", "group by two keys",
      select=[bw.count()], where=col("SearchPhrase") != "", group_by=["SearchEngineID", "SearchPhrase"], order_by=0, descending=True, limit=10),
    q("cb15", "hits", "SELECT UserID, count(*) c FROM {t} GROUP BY UserID ORDER BY c DESC LIMIT 10", "group by, many groups",
      select=[bw.count()], group_by=["UserID"], order_by=0, descending=True, limit=10),
    q("cb16", "hits", "SELECT UserID, SearchPhrase, count(*) c FROM {t} GROUP BY UserID, SearchPhrase ORDER BY c DESC LIMIT 10", "two keys, many groups",
      select=[bw.count()], group_by=["UserID", "SearchPhrase"], order_by=0, descending=True, limit=10),
    q("cb20", "hits", "SELECT count(*) FROM {t} WHERE URL LIKE '%google%'", "substring search",
      select=[bw.count()], where=col("URL").contains("google")),
    q("cb21", "hits", "SELECT SearchPhrase, min(URL), count(*) c FROM {t} WHERE URL LIKE '%google%' AND SearchPhrase <> '' GROUP BY SearchPhrase ORDER BY c DESC LIMIT 10", "substring and group",
      select=[bw.min("URL"), bw.count()], where=col("URL").contains("google") & (col("SearchPhrase") != ""), group_by=["SearchPhrase"], order_by=1, descending=True, limit=10),
    q("cb30", "hits", "SELECT SearchEngineID, ClientIP, count(*) c, sum(IsRefresh), avg(ResolutionWidth) FROM {t} WHERE SearchPhrase <> '' GROUP BY SearchEngineID, ClientIP ORDER BY c DESC LIMIT 10", "filter, two keys, three aggregates",
      select=[bw.count(), bw.sum("IsRefresh"), bw.avg("ResolutionWidth")], where=col("SearchPhrase") != "", group_by=["SearchEngineID", "ClientIP"], order_by=0, descending=True, limit=10),
    q("cb32", "hits", "SELECT WatchID, ClientIP, count(*) c, sum(IsRefresh), avg(ResolutionWidth) FROM {t} GROUP BY WatchID, ClientIP ORDER BY c DESC LIMIT 10", "nearly every row its own group",
      select=[bw.count(), bw.sum("IsRefresh"), bw.avg("ResolutionWidth")], group_by=["WatchID", "ClientIP"], order_by=0, descending=True, limit=10),
    q("cb33", "hits", "SELECT URL, count(*) c FROM {t} GROUP BY URL ORDER BY c DESC LIMIT 10", "group by long string",
      select=[bw.count()], group_by=["URL"], order_by=0, descending=True, limit=10),
    q("cb36", "hits", "SELECT URL, count(*) c FROM {t} WHERE CounterID = 62 AND EventDate BETWEEN DATE '2013-07-01' AND DATE '2013-07-31' AND DontCountHits = 0 AND IsRefresh = 0 AND URL <> '' GROUP BY URL ORDER BY c DESC LIMIT 10", "selective filter on a sorted column",
      select=[bw.count()], where=_counter & (col("DontCountHits") == 0) & (col("IsRefresh") == 0) & (col("URL") != ""), group_by=["URL"], order_by=0, descending=True, limit=10),

    q("taxi1", "taxi", "SELECT count(*), sum(total_amount) FROM {t} WHERE trip_distance > 10 AND passenger_count BETWEEN 2 AND 4", "two filters, one sum",
      select=[bw.count(), bw.sum("total_amount")], where=(col("trip_distance") > 10) & col("passenger_count").between(2, 4)),
    q("taxi2", "taxi", "SELECT payment_type, count(*), avg(tip_amount), sum(total_amount) FROM {t} GROUP BY payment_type", "group by, five groups",
      select=[bw.count(), bw.avg("tip_amount"), bw.sum("total_amount")], group_by=["payment_type"]),
    q("taxi3", "taxi", "SELECT pickup_location_id, count(*) c, avg(total_amount) FROM {t} WHERE payment_type = 'Credit card' GROUP BY pickup_location_id ORDER BY c DESC LIMIT 10", "string filter, group by integer",
      select=[bw.count(), bw.avg("total_amount")], where=col("payment_type") == "Credit card", group_by=["pickup_location_id"], order_by=0, descending=True, limit=10),
    q("taxi4", "taxi", "SELECT count(*), min(total_amount), max(total_amount), avg(tip_amount) FROM {t} WHERE total_amount > 500", "very selective: late materialization",
      select=[bw.count(), bw.min("total_amount"), bw.max("total_amount"), bw.avg("tip_amount")], where=col("total_amount") > 500),
    q("taxi5", "taxi", "SELECT count(*), avg(fare_amount) FROM {t} WHERE pickup_datetime >= TIMESTAMP '2019-02-10' AND pickup_datetime < TIMESTAMP '2019-02-11'", "one day out of 59",
      select=[bw.count(), bw.avg("fare_amount")], where=(col("pickup_datetime") >= dt.datetime(2019, 2, 10)) & (col("pickup_datetime") < dt.datetime(2019, 2, 11))),
    q("taxi6", "taxi", "SELECT sum(fare_amount * (1 - tip_amount / 100) + tolls_amount) FROM {t} WHERE passenger_count = 1", "expression",
      select=[bw.sum(col("fare_amount") * (1 - col("tip_amount") / 100) + col("tolls_amount"))], where=col("passenger_count") == 1),
    q("taxi7", "taxi", "SELECT z.borough, count(*), sum(t.fare_amount) FROM {t} t JOIN zones z ON t.pickup_location_id = z.zone_id GROUP BY z.borough", "join with 265 zones",
      select=[bw.count(), bw.sum("fare_amount")], group_by=[bw.dim("borough")], dims=lambda d: bw.Join(d["zones"], on=("pickup_location_id", "zone_id"))),

    q("sens1", "sensors", "SELECT count(*), avg(temperature) FROM {t} WHERE ts BETWEEN TIMESTAMP '2023-11-15' AND TIMESTAMP '2023-11-15 01:00:00'", "short time range on sorted data",
      select=[bw.count(), bw.avg("temperature")], where=col("ts").between(dt.datetime(2023, 11, 15), dt.datetime(2023, 11, 15, 1))),
    q("sens2", "sensors", "SELECT count(*) FROM {t} WHERE temperature > 27.5 AND voltage < 3.28", "two decimal filters",
      select=[bw.count()], where=(col("temperature") > 27.5) & (col("voltage") < 3.28)),
    q("sens3", "sensors", "SELECT device, avg(temperature), max(voltage) FROM {t} WHERE status <> 0 GROUP BY device", "rare status, 500 groups",
      select=[bw.avg("temperature"), bw.max("voltage")], where=col("status") != 0, group_by=["device"]),
    q("sens4", "sensors", "SELECT sum(noise), avg(noise) FROM {t}", "floats that do not compress",
      select=[bw.sum("noise"), bw.avg("noise")]),
]

SKIPPED = """ClickBench has 43 queries. Those left out need count(distinct), regexp_replace, date_trunc or extract,
length(), CASE, HAVING, OFFSET, ORDER BY without GROUP BY, or SELECT *, which this engine does not have. Q0, Q13, Q17, Q29,
Q31, Q34 to Q35 and Q37 to Q41 are close to one that is in the list, or trivial."""
