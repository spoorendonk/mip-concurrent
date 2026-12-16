"""
mip-concurrent's C++ entry point; use mip_concurrent.solve.
"""
from __future__ import annotations
import typing
__all__: list[str] = ['default_mip_abs_gap', 'default_mip_rel_gap', 'keywords', 'solve']
def solve(model_path: str, options: dict, on_incumbent: typing.Any) -> dict:
    """
    Races the model file at `model_path` with `options`, the executable's flags as keywords, and returns its result as a dict; `on_incumbent`, unless None, is called with each new incumbent's time, objective, worker and source. An option the executable refuses raises ValueError, an unusable model, config or log directory, or a race whose every HiGHS worker failed, RuntimeError.
    """
default_mip_abs_gap: float = 1e-06
default_mip_rel_gap: float = 0.0001
keywords: list = ['time_limit', 'threads', 'seat_threads', 'memory_limit', 'seed', 'config', 'log_dir', 'solution_file', 'solution_dir', 'mip_rel_gap', 'mip_abs_gap', 'no_heuristics', 'early_fj', 'no_exchange', 'no_solution_exchange', 'no_bound_sharing', 'no_bound_exchange', 'integer_bounds_only', 'bound_import_any', 'confine_dual_reductions', 'dual_worker_import_only', 'import_tries', 'repair_imports', 'no_permute_rows', 'no_seat_local_search', 'no_local_mip_violation_patience', 'dfs_seats', 'no_heuristic_presolve', 'crossover_restarts', 'no_lns_least_violated_start', 'lns_time_limit', 'lns_min_improve', 'lns_live_cutoff', 'lns_extended_operators', 'no_lns_pool_bounds', 'fj_effort', 'fj_patience', 'local_mip_effort', 'local_mip_patience', 'local_mip_restart', 'local_mip_restart_weights', 'root_lp_race', 'root_lp_race_min_nonzeros']
