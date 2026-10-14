#pragma once

// HiGHS's bundled instances, `check/instances` in the fetched tree.  Defined
// in one translation unit, the only one compiled with the absolute path: a
// define on every test would make each test's compile command differ per
// checkout, and ccache miss on every test in each fresh push-gate worktree.
// `constinit`, so a test's namespace-scope string may be built from it.
extern constinit const char* const kInstancesPath;
