import functools
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / p) for p in ("python", "tests/py", "bench")]

def pytest_addoption(parser):
    parser.addoption("--split", action="store_true", help="cut every table into several files, and open these as one table: tests/py/split.py")


@pytest.fixture(autouse=True, scope="session")
def _split(request):
    from split import split
    if not request.config.getoption("--split"):
        yield
        return
    with split():
        yield


NEEDS = {"hits": ["hits_0", "hits_1"], "taxi": ["taxi_2019_01", "taxi_2019_02"]}


@pytest.fixture(scope="session")
def files(tmp_path_factory):
    """name -> an open file with this dataset, written when it is first used. Skips the test when its source is not in data/."""
    import common

    import barrow as bw
    path = tmp_path_factory.mktemp("data")

    @functools.cache
    def get(name):
        bw.write_table(common.dataset(name), path / f"{name}.brw", text="auto")       # the default never uses zstd
        return bw.open(path / f"{name}.brw")

    def there(name):
        for source in NEEDS.get(name, []):
            if not (common.DATA / f"{source}.parquet").exists():
                pytest.skip(f"data/{source}.parquet is not there")
        return get(name)
    return there
