"""Concurrent MIP solving: the race of the ``mip-concurrent`` executable.

One call, :func:`solve`, runs the race on a model file, or on a highspy
``Highs`` object's model, with the executable's options and returns its
:class:`Result`.
"""

from __future__ import annotations

import importlib.metadata
import os
import tempfile
from collections.abc import Callable
from dataclasses import dataclass
from typing import Any

from . import _core

__all__ = ["Incumbent", "Result", "WorkerRow", "__version__", "solve"]

# The wheel's metadata, which scikit-build-core reads from kVersion
# (src/version.h), the executable's version.
__version__: str = importlib.metadata.version("mip-concurrent")
"""The package's version, the ``mip-concurrent`` executable's, as
``mip-concurrent --version`` and ``python -m mip_concurrent --version`` print
it."""


@dataclass(frozen=True)
class Incumbent:
    """One improvement of the race's best objective, as the executable prints
    in its live table."""

    time: float
    """Wall-clock seconds since the race started."""
    objective: float
    """The new best objective, offset included."""
    worker: int
    """The worker that found it."""
    source: str
    """What found it, the live table's letter: ``L`` an LNS worker, ``M`` a
    LocalMIP worker, ``J`` an FJ worker, or the letter HiGHS's own log gives a
    HiGHS seat's solution; ``*`` when unknown."""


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
    trace: list[Incumbent]
    """Every improvement of the best objective, in order, the last one the
    objective reported (up to a relative 1e-9); empty without a solution."""


# What solve() calls on a model object, as highspy's Highs has them.
_HIGHS_CALLS = (
    "getLp",
    "getModel",
    "passModel",
    "readModel",
    "setOptionValue",
    "writeModel",
)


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
    on_incumbent: Callable[[Incumbent], object] | None = None,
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
    first to check that every column kept its integrality.  The race runs
    mip-concurrent's own HiGHS, not the object's: highspy is a module of its
    own around its own HiGHS, whose objects this one cannot take, hence the
    file.  The object, its names included, is left as it was.  To hand the
    race's solution back to it::

        if result.solution:
            n = len(result.solution)
            h.setSolution(n, range(n), result.solution)

    The keywords are the executable's options with their defaults:
    ``time_limit`` is ``--time-limit`` (``None``: no limit), ``threads`` is
    ``--threads`` (``None``: the physical cores), and so on.  Every other
    option is a keyword in ``switches``, its flag's name with underscores:
    ``True`` sets a switch (``no_heuristics=True`` is ``--no-heuristics``; on
    an option that takes a value it is a usage error), ``None`` or ``False``
    leaves it out (the default stays), and any other value is the flag's
    value: a number, a path or text, as the flag takes (``lns_time_limit=3``
    is ``--lns-time-limit 3``, ``log_dir="logs"`` writes each worker's log
    there, ``solution_file="x.sol"`` the reported solution and
    ``solution_dir="sols"`` a file per incumbent).

    ``on_incumbent``, when given, is called with each :class:`Incumbent` of
    the trace, in order, on the calling thread, about a tenth of a second
    after the race found it and the rest before ``solve`` returns.  An
    exception from it stops the race and is raised.

    The GIL is released while the race runs; Ctrl-C stops it and raises
    :class:`KeyboardInterrupt` (during the model's read, once the read ends).

    Raises:
        TypeError: a ``model`` that is neither a path nor such an object,
            or an ``on_incumbent`` that is not callable.
        ValueError: an option the executable refuses (its exit status 2).
        RuntimeError: a model, config, log directory, solution file or
            solution directory that cannot be used (a model the object
            cannot write, or writes with a column's integrality changed,
            included), or a race whose every HiGHS worker failed before
            its time limit (its exit status 1).
    """
    options: dict[str, object] = {
        "seed": seed,
        "mip_rel_gap": mip_rel_gap,
        "mip_abs_gap": mip_abs_gap,
        "time_limit": time_limit,
        "threads": threads,
        "config": config,
    }
    options.update(switches)
    if on_incumbent is not None and not callable(on_incumbent):
        raise TypeError(
            f"on_incumbent takes a callable, not {type(on_incumbent).__name__}"
        )
    hand_over = (
        None
        if on_incumbent is None
        else lambda time, objective, worker, source: on_incumbent(
            Incumbent(time, objective, worker, source)
        )
    )
    if isinstance(model, (str, os.PathLike)):
        return _race(os.fspath(model), options, hand_over)
    if not all(callable(getattr(model, name, None)) for name in _HIGHS_CALLS):
        raise TypeError(
            "solve() takes a model file's path or a highspy Highs (an object "
            f"with {', '.join(_HIGHS_CALLS)}), not {type(model).__name__}"
        )
    with tempfile.TemporaryDirectory(prefix="mip_concurrent_") as directory:
        path = os.path.join(directory, "model.mps")
        _write_mps(model, path)
        return _race(path, options, hand_over)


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


def _race(
    path: str,
    options: dict[str, object],
    on_incumbent: Callable[[float, float, int], object] | None,
) -> Result:
    raw = _core.solve(path, options, on_incumbent)
    workers = [WorkerRow(**row) for row in raw.pop("workers")]
    trace = [Incumbent(*entry) for entry in raw.pop("trace")]
    return Result(**raw, workers=workers, trace=trace)
