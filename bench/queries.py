"""The queries, each as SQL (for DuckDB and polars) and as a barrow call.

`{t}` stands for the table. ClickBench queries keep their official numbers, counted from 0. The taxi, sensor
and "adv" queries are ours. The "adv" queries were chosen to be bad for barrow. A query that barrow could
not express when the list was made is not in it. It still cannot express 2 of the 43 in ClickBench: see SKIPPED."""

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
            args["join"] = dims({**dim_files, "self": f})
        return f.query(select=list(select), threads=threads, **args, **switches)
    return Query(name, data, sql, run, what, ordered)


def rows(name, data, sql, what, *, columns=None, where=None):
    """A query that gives rows and not aggregates."""
    return Query(name, data, sql, lambda f, dim_files, threads, **switches: f.scan(columns, where=where, threads=threads).to_arrow(), what)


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
    q("cb31", "hits", "SELECT WatchID, ClientIP, count(*) c, sum(IsRefresh), avg(ResolutionWidth) FROM {t} WHERE SearchPhrase <> '' GROUP BY WatchID, ClientIP ORDER BY c DESC LIMIT 10", "filter, nearly every row its own group",
      select=[bw.count(), bw.sum("IsRefresh"), bw.avg("ResolutionWidth")], where=col("SearchPhrase") != "", group_by=["WatchID", "ClientIP"], order_by=0, descending=True, limit=10),
    q("cb32", "hits", "SELECT WatchID, ClientIP, count(*) c, sum(IsRefresh), avg(ResolutionWidth) FROM {t} GROUP BY WatchID, ClientIP ORDER BY c DESC LIMIT 10", "nearly every row its own group",
      select=[bw.count(), bw.sum("IsRefresh"), bw.avg("ResolutionWidth")], group_by=["WatchID", "ClientIP"], order_by=0, descending=True, limit=10),
    q("cb33", "hits", "SELECT URL, count(*) c FROM {t} GROUP BY URL ORDER BY c DESC LIMIT 10", "group by long string",
      select=[bw.count()], group_by=["URL"], order_by=0, descending=True, limit=10),
    q("cb35", "hits", "SELECT ClientIP, count(*) c FROM {t} GROUP BY ClientIP ORDER BY c DESC LIMIT 10", "group by integer, one key of four",
      select=[bw.count()], group_by=["ClientIP"], order_by=0, descending=True, limit=10),
    q("cb36", "hits", "SELECT URL, count(*) c FROM {t} WHERE CounterID = 62 AND EventDate BETWEEN DATE '2013-07-01' AND DATE '2013-07-31' AND DontCountHits = 0 AND IsRefresh = 0 AND URL <> '' GROUP BY URL ORDER BY c DESC LIMIT 10", "selective filter on a sorted column",
      select=[bw.count()], where=_counter & (col("DontCountHits") == 0) & (col("IsRefresh") == 0) & (col("URL") != ""), group_by=["URL"], order_by=0, descending=True, limit=10),
    q("cb37", "hits", "SELECT Title, count(*) c FROM {t} WHERE CounterID = 62 AND EventDate BETWEEN DATE '2013-07-01' AND DATE '2013-07-31' AND DontCountHits = 0 AND IsRefresh = 0 AND Title <> '' GROUP BY Title ORDER BY c DESC LIMIT 10", "as cb36, by title",
      select=[bw.count()], where=_counter & (col("DontCountHits") == 0) & (col("IsRefresh") == 0) & (col("Title") != ""), group_by=["Title"], order_by=0, descending=True, limit=10),
    # The next three have an OFFSET in ClickBench. Here they give all groups.
    q("cb38", "hits", "SELECT URL, count(*) c FROM {t} WHERE CounterID = 62 AND EventDate BETWEEN DATE '2013-07-01' AND DATE '2013-07-31' AND IsRefresh = 0 AND IsLink <> 0 AND IsDownload = 0 GROUP BY URL ORDER BY c DESC", "as cb36, only links",
      select=[bw.count()], where=_counter & (col("IsRefresh") == 0) & (col("IsLink") != 0) & (col("IsDownload") == 0), group_by=["URL"], order_by=0, descending=True),
    q("cb40", "hits", "SELECT URLHash, EventDate, count(*) c FROM {t} WHERE CounterID = 62 AND EventDate BETWEEN DATE '2013-07-01' AND DATE '2013-07-31' AND IsRefresh = 0 AND TraficSourceID IN (-1, 6) AND RefererHash = 3594120000172545465 GROUP BY URLHash, EventDate ORDER BY c DESC", "as cb36, only one referer",
      select=[bw.count()], where=_counter & (col("IsRefresh") == 0) & col("TraficSourceID").isin([-1, 6]) & (col("RefererHash") == 3594120000172545465), group_by=["URLHash", "EventDate"], order_by=0, descending=True),
    q("cb41", "hits", "SELECT WindowClientWidth, WindowClientHeight, count(*) c FROM {t} WHERE CounterID = 62 AND EventDate BETWEEN DATE '2013-07-01' AND DATE '2013-07-31' AND IsRefresh = 0 AND DontCountHits = 0 AND URLHash = 2868770270353813622 GROUP BY WindowClientWidth, WindowClientHeight ORDER BY c DESC", "as cb36, only one page",
      select=[bw.count()], where=_counter & (col("IsRefresh") == 0) & (col("DontCountHits") == 0) & (col("URLHash") == 2868770270353813622), group_by=["WindowClientWidth", "WindowClientHeight"], order_by=0, descending=True),

    q("taxi1", "taxi", "SELECT count(*), sum(total_amount) FROM {t} WHERE trip_distance > 10 AND passenger_count BETWEEN 2 AND 4", "two filters, one sum",
      select=[bw.count(), bw.sum("total_amount")], where=(col("trip_distance") > 10) & col("passenger_count").between(2, 4)),
    q("taxi2", "taxi", "SELECT payment_type, count(*), avg(tip_amount), sum(total_amount) FROM {t} GROUP BY payment_type", "group by, four groups",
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

    # Chosen to be bad for barrow. When they were added, it lost adv1 to adv3 to DuckDB's own file, adv4 and adv5 on
    # 8 threads, and adv6 on 1 thread. adv7 to adv10 were tried for the same reason, and it won them. Then joins,
    # expressions and large results became faster. It still loses adv2, and adv3 and adv6 on 1 thread. adv1 needs one sum since decision 120.
    q("adv1", "hits", "SELECT " + ", ".join(f"sum(ResolutionWidth + {k})" for k in range(90)) + " FROM {t}", "ClickBench Q29: DuckDB makes one sum of 90",
      select=[bw.sum(col("ResolutionWidth") + k) for k in range(90)]),
    q("adv2", "hits", "SELECT d.SearchEngineID, count(*) FROM {t} t JOIN {t} d ON t.WatchID = d.WatchID WHERE t.AdvEngineID <> 0 GROUP BY d.SearchEngineID", "few rows join a table of 2,000,000",
      select=[bw.count()], where=col("AdvEngineID") != 0, group_by=[bw.dim("SearchEngineID")], dims=lambda d: bw.Join(d["self"], on="WatchID")),
    q("adv3", "hits", "SELECT d.SearchEngineID, count(*) FROM {t} t JOIN {t} d ON t.WatchID = d.WatchID WHERE d.AdvEngineID <> 0 GROUP BY d.SearchEngineID", "join with few rows of a large table",
      select=[bw.count()], group_by=[bw.dim("SearchEngineID")], dims=lambda d: bw.Join(d["self"], on="WatchID", where=col("AdvEngineID") != 0)),
    q("adv4", "hits", "SELECT d.URL, count(*) c FROM {t} t JOIN {t} d ON t.WatchID = d.WatchID WHERE t.IsRefresh = 1 GROUP BY d.URL ORDER BY c DESC LIMIT 10", "group by a string of a large joined table",
      select=[bw.count()], where=col("IsRefresh") == 1, group_by=[bw.dim("URL")], order_by=0, descending=True, limit=10, dims=lambda d: bw.Join(d["self"], on="WatchID")),
    q("adv6", "hits", "SELECT EventTime, count(*) c FROM {t} GROUP BY EventTime ORDER BY c DESC LIMIT 10", "many groups that are not clustered",
      select=[bw.count()], group_by=["EventTime"], order_by=0, descending=True, limit=10),
    q("adv7", "hits", "SELECT count(*) FROM {t} WHERE OriginalURL LIKE '%metrika%'", "substring in long strings that zstd packs better",
      select=[bw.count()], where=col("OriginalURL").contains("metrika")),
    q("adv8", "hits", "SELECT min(URL), max(URL), min(Title), max(Referer) FROM {t}", "smallest and largest strings",
      select=[bw.min("URL"), bw.max("URL"), bw.min("Title"), bw.max("Referer")]),
    rows("adv9", "hits", "SELECT * FROM {t} WHERE URL LIKE '%google%'", "all 105 columns of 232 rows", where=col("URL").contains("google")),
    rows("adv10", "taxi", "SELECT * FROM {t} WHERE total_amount > 100", "all columns of 22,204 rows", where=col("total_amount") > 100),
]

# For the timings only: the tests compare results in Python, which would take half a minute here.
LARGE = [
    q("adv5", "hits", "SELECT URL, count(*) FROM {t} GROUP BY URL", "a result of 693,261 long strings",
      select=[bw.count()], group_by=["URL"]),
]

SKIPPED = """ClickBench has 43 queries, and 22 are in the list, Q29 as adv1. barrow cannot express 2:
Q27 and Q28 need HAVING, and Q28 regexp_replace too. Q18 and Q42 need parts of a time, and Q39 CASE. Q4, Q5, Q8 to Q11, Q13
and Q22 need count(distinct), and Q23 to Q26 are ORDER BY without GROUP BY. barrow had none of these when the list was made.
sql.py measures them, and results/sql.json has their times. The other 4: Q0 counts all rows, Q17 is Q16 with
a LIMIT but no order, Q19 finds no rows in these 2 of 100 files, and Q34 is Q33 with a constant. As SQL over bw.dataset
all 43 run: see clickbench.py."""
