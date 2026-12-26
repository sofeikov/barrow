#!/bin/sh
# Downloads the benchmark data into data/. Files that are already there are kept.
set -e
cd "$(dirname "$0")/.."
mkdir -p data
get() {
    [ -f "data/$1" ] && { echo "data/$1 is there"; return; }
    curl -fL --retry 3 -o "data/$1.part" "$2"
    mv "data/$1.part" "data/$1"
}
for i in 0 1; do
    get "hits_$i.parquet" "https://datasets.clickhouse.com/hits_compatible/athena_partitioned/hits_$i.parquet"
done
for m in 1 2; do
    get "taxi_2019_0$m.parquet" "https://arrow-datasets.s3.amazonaws.com/nyc-taxi/year=2019/month=$m/part-0.parquet"
done
