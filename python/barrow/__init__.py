"""barrow: a columnar file format that is scanned without decoding it first."""

from ._lib import BarrowError
from .writer import write_table

__all__ = ["BarrowError", "write_table"]
