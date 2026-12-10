"""``python -m mip_concurrent --version``: the line ``mip-concurrent --version``
prints.  The race itself is :func:`mip_concurrent.solve`, or the executable."""

from __future__ import annotations

import sys

from . import __version__

USAGE = "usage: python -m mip_concurrent --version"


def main(argv: list[str] | None = None) -> int:
    args = sys.argv[1:] if argv is None else argv
    if args == ["--version"]:
        print(f"mip-concurrent {__version__}")
        return 0
    print(USAGE, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
