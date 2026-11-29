"""
The race of mip-concurrent's command line; use mip_concurrent.solve.
"""
from __future__ import annotations
import collections.abc
__all__: list[str] = ['default_mip_abs_gap', 'default_mip_rel_gap', 'solve']
def solve(args: collections.abc.Sequence[str]) -> dict:
    """
    Runs the race the executable runs for `args` (its flags, the model first) and returns its result as a dict. A usage error raises ValueError, an unusable model, config or log directory RuntimeError.
    """
default_mip_abs_gap: float = 1e-06
default_mip_rel_gap: float = 0.0001
