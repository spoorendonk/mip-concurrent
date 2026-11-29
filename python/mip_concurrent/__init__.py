"""Concurrent MIP solving: the race of the ``mip-concurrent`` executable.

One call, :func:`solve`, runs the race on a model file with the
executable's options and returns its :class:`Result`.
"""

from __future__ import annotations

import os
from dataclasses import dataclass

from . import _core

__all__ = ["Result", "WorkerRow", "solve"]


@dataclass(frozen=True)
class WorkerRow:
    """One worker's line of the executable's worker table."""

    worker: int
    """The worker's index in the race."""
    seat: str
    """Its portfolio entry's name."""
    status: str
    """How it ended: ``optimal``, ``infeasible``, ``unbounded``,
    ``unbounded or infeasible``, ``stopped``, ``other limit`` or ``error``."""
    primal_bound: float
    """Its best objective, in the model's sense; an infinity without one."""
    dual_bound: float
    """The bound it proved; an infinity without one."""
    run_time: float
    """Seconds it ran."""
    published: int
    """Solutions it published to the race's pool."""
    imported: int
    """Pooled solutions it imported."""
    rejected: int
    """Pooled solutions it refused."""
    detail: str
    """Why it failed, for a worker in ``error``; empty otherwise."""


@dataclass(frozen=True)
class Result:
    """What the race found, as the executable prints it."""

    status: str
    """``optimal``, ``infeasible``, ``unbounded``, ``unbounded or infeasible``,
    ``time limit`` or ``interrupted``."""
    reason: str
    """Why the race stopped, e.g. ``gap limit reached``."""
    objective: float
    """The best objective, offset included; an infinity without a solution."""
    dual_bound: float
    """The best proven bound; an infinity without one."""
    gap: float
    """HiGHS's relative gap between the two; ``inf`` without a solution."""
    solution: list[float]
    """The best solution, one value per column of the model; empty without one."""
    winner: int | None
    """The worker whose solution is reported; ``None`` without one."""
    winner_seat: str | None
    """That worker's seat."""
    run_time: float
    """Wall-clock seconds of the race."""
    workers: list[WorkerRow]
    """One row per worker."""


def _flag(name: str) -> str:
    return "--" + name.replace("_", "-")


def solve(
    model_path: str | os.PathLike[str],
    *,
    time_limit: float | None = None,
    threads: int | None = None,
    seed: int = 0,
    config: str | os.PathLike[str] | None = None,
    mip_rel_gap: float = 1e-4,
    mip_abs_gap: float = 1e-6,
    **switches: object,
) -> Result:
    """Run the race on the model at ``model_path``, as ``mip-concurrent`` does.

    The keywords are the executable's options with their defaults:
    ``time_limit`` is ``--time-limit`` (``None``: no limit), ``threads`` is
    ``--threads`` (``None``: the physical cores), and so on.  Every other
    option is a keyword in ``switches``, its flag's name with underscores:
    ``True`` gives a flag alone (``no_heuristics=True`` is
    ``--no-heuristics``; on an option that takes a value it is a usage error),
    ``None`` or ``False`` leaves it out (the default stays), and any other
    value is the flag's argument (``lns_time_limit=3`` is
    ``--lns-time-limit 3``, ``log_dir="logs"`` writes each worker's log there).

    The GIL is released while the race runs; Ctrl-C stops it and raises
    :class:`KeyboardInterrupt` (during the model's read, once the read ends).

    Raises:
        ValueError: an option the executable refuses (its exit status 2).
        RuntimeError: a model, config or log directory that cannot be used,
            or a race whose every HiGHS worker failed (its exit status 1).
    """
    path = os.fspath(model_path)
    # A leading dash would read as a flag.
    args = ["./" + path if path.startswith("-") else path, "--seed", str(seed)]
    args += ["--mip-rel-gap", repr(float(mip_rel_gap))]
    args += ["--mip-abs-gap", repr(float(mip_abs_gap))]
    if time_limit is not None:
        args += ["--time-limit", repr(float(time_limit))]
    if threads is not None:
        args += ["--threads", str(threads)]
    if config is not None:
        args += ["--config", os.fspath(config)]
    for name, value in switches.items():
        if value is None or value is False:
            continue
        args.append(_flag(name))
        if value is not True:
            args.append(
                os.fspath(value) if isinstance(value, os.PathLike) else str(value)
            )
    raw = _core.solve(args)
    workers = [WorkerRow(**row) for row in raw.pop("workers")]
    winner = raw["winner"]
    return Result(
        **raw,
        winner_seat=None if winner is None else workers[winner].seat,
        workers=workers,
    )
