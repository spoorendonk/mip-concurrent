"""solve() on a highspy Highs object (run by smoke.py, highspy pinned there)."""

from __future__ import annotations

from pathlib import Path

import highspy
import mip_concurrent
import pytest
from common import FLUGPL


def quiet_highs() -> highspy.Highs:
    h = highspy.Highs()
    h.setOptionValue("output_flag", False)
    return h


def test_built_model_races_and_takes_the_solution_back() -> None:
    # A maximization with an offset, a continuous column with a cost that is
    # not a short binary fraction, and a column in no row and no objective:
    # what the MPS round trip has to carry over.  Its name repeats one, and
    # the rows have none, which writeModel would rename in the model it
    # writes.
    h = quiet_highs()
    x = h.addIntegral(lb=0, ub=10, name="x")
    y = h.addIntegral(lb=0, ub=10, name="y")
    z = h.addVariable(lb=0, ub=highspy.kHighsInf, name="z")
    h.addIntegral(lb=0, ub=1, name="x")
    h.addConstr(3 * x + 2 * y + z <= 17.5)
    h.addConstr(x - y >= -2)
    h.maximize(5 * x + 4 * y + 0.1 * z + 0.3)  # highspy's own solve
    assert h.getModelStatus() == highspy.HighsModelStatus.kOptimal
    reference = h.getInfo().objective_function_value
    names = (list(h.getLp().col_names_), list(h.getLp().row_names_))

    result = mip_concurrent.solve(h, threads=2, time_limit=10, mip_rel_gap=0)
    assert result.status == "optimal"
    assert result.objective == pytest.approx(reference, rel=1e-9)
    assert len(result.solution) == h.getNumCol()
    assert (list(h.getLp().col_names_), list(h.getLp().row_names_)) == names

    n = len(result.solution)
    assert h.setSolution(n, range(n), result.solution) == highspy.HighsStatus.kOk
    assert list(h.getSolution().col_value) == result.solution


def test_read_model_matches_the_file_path() -> None:
    h = quiet_highs()
    assert h.readModel(str(FLUGPL)) == highspy.HighsStatus.kOk
    from_object = mip_concurrent.solve(h, threads=2, time_limit=10, mip_rel_gap=0)
    from_path = mip_concurrent.solve(FLUGPL, threads=2, time_limit=10, mip_rel_gap=0)
    assert from_object.status == from_path.status == "optimal"
    assert from_object.objective == pytest.approx(from_path.objective, rel=1e-9)
    assert len(from_object.solution) == len(from_path.solution)


def test_object_without_highs_calls_is_a_type_error() -> None:
    class WriteOnly:
        def writeModel(self, path: str) -> int:
            return 0

    for model in (object(), 42, b"model.mps", WriteOnly()):
        with pytest.raises(TypeError, match="writeModel"):
            mip_concurrent.solve(model, threads=2)


class FakeHighs:
    """The calls solve() makes on a Highs, writing an empty MPS file."""

    def __init__(self) -> None:
        self.integrality_ = [1]

    def getLp(self) -> FakeHighs:
        return self

    def getModel(self) -> None:
        return None

    def passModel(self, model: None) -> int:
        return 0

    def readModel(self, path: str) -> int:
        return 0

    def setOptionValue(self, name: str, value: object) -> int:
        return 0

    def writeModel(self, path: str) -> int:
        Path(path).write_text("NAME\nENDATA\n")
        return 0


def test_failing_write_model_is_a_runtime_error() -> None:
    class Failing(FakeHighs):
        def writeModel(self, path: str) -> int:
            return -1  # HiGHS's kError

    with pytest.raises(RuntimeError, match="could not write"):
        mip_concurrent.solve(Failing(), threads=2)


def test_integrality_lost_in_the_file_is_a_runtime_error() -> None:
    # HiGHS's MPS writer before v1.16.1 can do this to an empty column.
    class LosesIntegrality(FakeHighs):
        def readModel(self, path: str) -> int:
            self.integrality_ = [0]
            return 0

    with pytest.raises(RuntimeError, match="integrality"):
        mip_concurrent.solve(LosesIntegrality(), threads=2)
