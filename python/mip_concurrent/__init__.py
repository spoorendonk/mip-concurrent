"""Concurrent MIP solving: the race of the ``mip-concurrent`` executable.

One call, :func:`solve`, runs the race on a model file, or on a highspy
``Highs`` object's model, with the executable's options and returns its
:class:`Result`.
"""

from __future__ import annotations

import os
import tempfile
from dataclasses import dataclass
from typing import Any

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


# What solve() calls on a model object, as highspy's Highs has them.
_HIGHS_CALLS = (
    "getLp",
    "getModel",
    "passModel",
    "readModel",
    "setOptionValue",
    "writeModel",
)


def _flag(name: str) -> str:
    return "--" + name.replace("_", "-")


def solve(
    model: str | os.PathLike[str] | object,
    /,
    *,
    time_limit: float | None = None,
    threads: int | None = None,
    seed: int = 0,
    config: str | os.PathLike[str] | None = None,
    mip_rel_gap: float = 1e-4,
    mip_abs_gap: float = 1e-6,
    **switches: object,
) -> Result:
    """Run the race on ``model``, as ``mip-concurrent`` does.

    ``model`` is a model file's path (``.mps``, ``.lp``, gzipped too) or a
    highspy ``Highs`` object (or any object with HiGHS's ``getLp``,
    ``getModel``, ``passModel``, ``readModel``, ``setOptionValue`` and
    ``writeModel`` and a constructor without arguments).  Its model goes to a
    fresh, silent object of its type, which writes it to a temporary MPS file
    that is raced and deleted: HiGHS writes every number at 17 significant
    digits, so the race reads the same numbers, and the file is read back
    first to check that every column kept its integrality.  The race runs mip-concurrent's own HiGHS, not the
    object's, and leaves the object, its names included, as it was.  To hand
    the race's solution back to it::

        if result.solution:
            n = len(result.solution)
            h.setSolution(n, range(n), result.solution)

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
        TypeError: a ``model`` that is neither a path nor such an object.
        ValueError: an option the executable refuses (its exit status 2).
        RuntimeError: a model, config or log directory that cannot be used
            (a model the object cannot write, or writes with a column's
            integrality changed, included), or a race whose every
            HiGHS worker failed (its exit status 1).
    """
    args = ["--seed", str(seed)]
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
    if isinstance(model, (str, os.PathLike)):
        path = os.fspath(model)
        # A leading dash would read as a flag.
        return _race(["./" + path if path.startswith("-") else path, *args])
    if not all(callable(getattr(model, name, None)) for name in _HIGHS_CALLS):
        raise TypeError(
            "solve() takes a model file's path or a highspy Highs (an object "
            f"with {', '.join(_HIGHS_CALLS)}), not {type(model).__name__}"
        )
    with tempfile.TemporaryDirectory(prefix="mip_concurrent_") as directory:
        path = os.path.join(directory, "model.mps")
        _write_mps(model, path)
        return _race([path, *args])


def _write_mps(model: Any, path: str) -> None:
    # A copy writes the file: writeModel renames blank, spaced or duplicate
    # names in the model it writes, and the copy's log is off.  It is freed
    # on return, before the race.
    copy = type(model)()
    copy.setOptionValue("output_flag", False)
    # HiGHS's kError is -1; a warning (1), e.g. for names it made up, still
    # writes the file.
    if (
        int(copy.passModel(model.getModel())) < 0
        or int(copy.writeModel(path)) < 0
        or not os.path.isfile(path)
    ):
        raise RuntimeError("solve() could not write the object's model as MPS")
    # HiGHS's MPS writer before v1.16.1 leaves a column without cost or
    # coefficients wherever the last integer marker put it, so it can come
    # back integer when it was continuous, or the other way: read it back.
    integrality = _integer_columns(copy.getLp().integrality_)
    if (
        int(copy.readModel(path)) < 0
        or _integer_columns(copy.getLp().integrality_) != integrality
    ):
        raise RuntimeError(
            "the object's HiGHS writes this model's integrality wrongly as "
            "MPS (an empty column's, before HiGHS v1.16.1)"
        )


def _integer_columns(integrality: Any) -> dict[int, int]:
    # An LP's integrality is empty, the same as all continuous (0).
    return {j: int(kind) for j, kind in enumerate(integrality) if int(kind)}


def _race(args: list[str]) -> Result:
    raw = _core.solve(args)
    workers = [WorkerRow(**row) for row in raw.pop("workers")]
    winner = raw["winner"]
    return Result(
        **raw,
        winner_seat=None if winner is None else workers[winner].seat,
        workers=workers,
    )
