"""Draw the docs site's race figure, logo and favicon.

The figure is one race as its workers ran it: a lane per worker, a grey dot
for each new incumbent a HiGHS seat found itself, a ring for each it
imported from the pool, an orange dot wherever a worker found a new best
for the whole race, and the race's lead as a thick band passing from lane
to lane. The lead comes from what `mip-concurrent` prints (the worker
table and the incumbent trace, `incumbent <s> <objective> <worker>`, one
line per new best of the pool), the seats' own incumbents and imports from
their logs (`--log-dir`): each display line with a source letter is a new
incumbent, `X` (HiGHS's user solution) one imported. LocalMIP and LNS
workers write no log, so their lanes show their leads alone. The committed
figure is one race on INSTANCE, from the repository root:

    build/mip-concurrent momentum1.mps.gz --threads 16 --time-limit 600 \\
        --log-dir logs > race.log
    python3 docs/figures/make_race.py race.log logs

It writes, next to itself, `race-light.svg` and `race-dark.svg` (one per
Furo colour mode), `logo-light.svg` and `logo-dark.svg` (the sidebar logo:
racers in their lanes passing on what they find, fixed by LOGO_LANES and
LOGO_RUNGS, not drawn from the race) and `favicon.svg`; without a race log
it writes the logos and favicon alone. make_card.py then draws the link
cards from the light figure. The docs build uses the committed files and
never runs this script; the captions in docs/index.md and the README
describe them.
"""

import argparse
import math
import re
from dataclasses import dataclass, field
from pathlib import Path

HERE = Path(__file__).resolve().parent
# The race the captions describe: MIPLIB 2017's momentum1 at 16 threads and
# 600 s, from the hard run, where the lead passes between HiGHS seats, LNS
# and LocalMIP workers for eight minutes.
INSTANCE = "momentum1"

FIGURE_SIZE = (640.0, 360.0)
# Plot area insets: left, right, top, bottom (room for the worker names and
# the time axis).
INSETS = (112.0, 16.0, 8.0, 40.0)


@dataclass(frozen=True)
class Palette:
    """Colours of one Furo mode; `accent` is conf.py's color-brand-primary."""

    accent: str
    faded: str
    ink: str


LIGHT = Palette(accent="#c2410c", faded="#6b7280", ink="#374151")
DARK = Palette(accent="#fb923c", faded="#9ca3af", ink="#d1d5db")
# A browser tab may be light or dark: an orange between the two modes'.
FAVICON_ACCENT = "#ea580c"
FAVICON_FADED = "#8b919b"


@dataclass(frozen=True)
class Lead:
    """A new best of the race: when, and which worker found it."""

    time: float
    worker: int


@dataclass(frozen=True)
class Seat:
    """One worker: its seat's name and, for a HiGHS seat, its own new
    incumbents and imports (seconds), from its log."""

    name: str
    found: list[float] = field(default_factory=list)
    imported: list[float] = field(default_factory=list)


# A display line with a source letter: `Src Proc InQueue Leaves Expl% BestBound
# BestSol Gap Cuts InLp Confl LpIters Time`.
DISPLAY = re.compile(r"^ ([A-Za-z]) +\d+ +\d+ +\d+ +[\d.]+% +\S+ +\S+ +.* ([\d.]+)s$")


def read_seat(name: str, log: Path | None) -> Seat:
    """A worker's seat and, where it wrote a log, its incumbents and imports.
    The log's times run from the seat's own HiGHS start, a fraction of a
    second after the race's, which the figure's scale does not show."""
    seat = Seat(name)
    if log is not None and log.is_file():
        for line in log.read_text().splitlines():
            if match := DISPLAY.match(line):
                (seat.imported if match[1] == "X" else seat.found).append(
                    float(match[2])
                )
    return seat


WORKER_ROW = re.compile(r"^ +(\d+)  (\S+) ")
RUN_TIME = re.compile(r"^time +([\d.]+)$")
INCUMBENT = re.compile(r"^incumbent +([\d.]+) +\S+ +(\d+)$")


def read_race(text: str) -> tuple[list[str], list[Lead], float]:
    """The workers' seats, in worker order, the race's leads, in order, and
    its run time."""
    seats: dict[int, str] = {}
    leads = []
    run_time = 0.0
    for line in text.splitlines():
        if match := WORKER_ROW.match(line):
            seats[int(match[1])] = match[2]
        elif match := RUN_TIME.match(line):
            run_time = float(match[1])
        elif match := INCUMBENT.match(line):
            leads.append(Lead(float(match[1]), int(match[2])))
    if sorted(seats) != list(range(len(seats))):
        raise SystemExit("no worker table in the race's output")
    if not leads:
        raise SystemExit("no incumbent lines in the race's output: nothing to draw")
    if run_time <= 0:
        raise SystemExit("no `time` line in the race's output")
    return [seats[w] for w in range(len(seats))], leads, run_time


def nice_step(span: float, most: int) -> float:
    """The smallest 1, 2 or 5 times a power of ten giving at most `most` steps."""
    step = 10.0 ** math.floor(math.log10(span / most))
    for factor in (1, 2, 5, 10):
        if span / (step * factor) <= most:
            return step * factor
    return step * 10


@dataclass(frozen=True)
class Lanes:
    """Maps (seconds, worker) onto a canvas: one lane per worker, top to bottom."""

    left: float
    top: float
    width: float
    height: float
    t_end: float
    workers: int

    def x(self, t: float) -> float:
        return self.left + t / self.t_end * self.width

    def y(self, worker: int) -> float:
        return self.top + (worker + 0.5) * self.height / self.workers


def fit(workers: int, run_time: float) -> Lanes:
    """The lanes on FIGURE_SIZE, the time axis to the race's run time, cut
    to a whole tick (600 for a 600 s limit's 600.2)."""
    step = nice_step(run_time, 6)
    t_end = step * max(1, round(run_time / step))
    left, right, top, bottom = INSETS
    width, height = FIGURE_SIZE[0] - left - right, FIGURE_SIZE[1] - top - bottom
    return Lanes(left, top, width, height, t_end, workers)


def polyline(
    points: list[tuple[float, float]], color: str, width: float, opacity: float
) -> str:
    coords = " ".join(f"{x:.1f},{y:.1f}" for x, y in points)
    alpha = "" if opacity == 1.0 else f' stroke-opacity="{opacity}"'
    return (
        f'<polyline points="{coords}" fill="none" stroke="{color}" stroke-width="{width:.2f}"'
        f'{alpha} stroke-linejoin="round" stroke-linecap="round"/>'
    )


def svg(size: tuple[float, float], title: str, body: list[str]) -> str:
    """A standalone SVG document with a transparent background."""
    w, h = f"{size[0]:.0f}", f"{size[1]:.0f}"
    return "\n".join(
        [
            (
                f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" '
                f'viewBox="0 0 {w} {h}" role="img">'
            ),
            f"<title>{title}</title>",
            *body,
            "</svg>",
            "",
        ]
    )


# The figure's marks, on its FIGURE_SIZE canvas.
LANE_WIDTH = 1.25
LANE_OPACITY = 0.7
LEAD_WIDTH = 6.0
LEAD_OPACITY = 0.3
LEAD_RADIUS = 3.5
FOUND_RADIUS = 2.5
IMPORT_RADIUS = 3.75
IMPORT_STROKE = 1.5
FONT = 'font-family="system-ui, -apple-system, Segoe UI, sans-serif" font-size="11"'


def axis_marks(lanes: Lanes, seats: list[str], pal: Palette) -> list[str]:
    """The time axis, its ticks and labels, and each lane's seat name."""
    y0 = lanes.top + lanes.height
    body = [
        (
            f'<path d="M{lanes.left:.1f},{y0:.1f} H{lanes.left + lanes.width:.1f}" '
            f'fill="none" stroke="{pal.faded}" stroke-width="1"/>'
        )
    ]
    t_step = nice_step(lanes.t_end, 6)
    # Ticks up to the axis's end, which need not fall on one (350 s, steps of 100).
    for i in range(math.floor(lanes.t_end / t_step + 1e-9) + 1):
        x = lanes.x(i * t_step)
        body.append(
            f'<path d="M{x:.1f},{y0:.1f} v4" stroke="{pal.faded}" stroke-width="1"/>'
        )
        body.append(
            f'<text x="{x:.1f}" y="{y0 + 16:.1f}" fill="{pal.ink}" {FONT} '
            f'text-anchor="middle">{i * t_step:g}</text>'
        )
    body.append(
        f'<text x="{lanes.left + lanes.width / 2:.1f}" y="{y0 + 34:.1f}" fill="{pal.ink}" '
        f'{FONT} text-anchor="middle">seconds</text>'
    )
    body += [
        f'<text x="{lanes.left - 10:.1f}" y="{lanes.y(w) + 4:.1f}" fill="{pal.ink}" {FONT} '
        f'text-anchor="end">{seat}</text>'
        for w, seat in enumerate(seats)
    ]
    return body


def draw_figure(
    seats: list[Seat], leads: list[Lead], run_time: float, pal: Palette
) -> str:
    """A lane per worker with a HiGHS seat's own incumbents (grey dots) and
    imports (rings), an orange dot per new best of the race on its finder's
    lane, and the lead along the leader's lane until another finds better."""
    lanes = fit(len(seats), run_time)
    body = axis_marks(lanes, [seat.name for seat in seats], pal)
    body += [
        polyline(
            [(lanes.x(0), lanes.y(w)), (lanes.x(lanes.t_end), lanes.y(w))],
            pal.faded,
            LANE_WIDTH,
            LANE_OPACITY,
        )
        for w in range(len(seats))
    ]
    band: list[tuple[float, float]] = []
    for lead in leads:
        if band:
            band.append((lanes.x(lead.time), band[-1][1]))
        band.append((lanes.x(lead.time), lanes.y(lead.worker)))
    band.append((lanes.x(lanes.t_end), band[-1][1]))
    body.append(polyline(band, pal.accent, LEAD_WIDTH, LEAD_OPACITY))
    for w, seat in enumerate(seats):
        y = lanes.y(w)
        body += [
            f'<circle cx="{lanes.x(t):.1f}" cy="{y:.1f}" r="{FOUND_RADIUS}" fill="{pal.faded}"/>'
            for t in seat.found
        ]
        body += [
            f'<circle cx="{lanes.x(t):.1f}" cy="{y:.1f}" r="{IMPORT_RADIUS}" fill="none" '
            f'stroke="{pal.accent}" stroke-width="{IMPORT_STROKE}"/>'
            for t in seat.imported
        ]
    body += [
        f'<circle cx="{lanes.x(lead.time):.1f}" cy="{lanes.y(lead.worker):.1f}" '
        f'r="{LEAD_RADIUS}" fill="{pal.accent}"/>'
        for lead in leads
    ]
    title = f"A race of {len(seats)} workers on {INSTANCE}: who held the lead, and when"
    return svg(FIGURE_SIZE, title, body)


# The logo on a 64-unit grid: three lanes (racers), each ending in its racer
# at its own point of the race, and the rungs between lanes where they pass
# solutions and bounds on: (y, end of the lane) and (x, upper lane's y).
LOGO_LANES = [(16.0, 48.0), (32.0, 56.0), (48.0, 40.0)]
LOGO_RUNGS = [(20.0, 16.0), (32.0, 32.0), (42.0, 16.0)]
LOGO_START = 6.0


def draw_logo(accent: str, faded: str, size: float, icon: bool) -> str:
    """Racers in their lanes passing on what they find: the race as an
    algorithm, lanes in `faded`, rungs and racers in `accent`.

    An `icon` has strokes heavy enough to read at 16 pixels.
    """
    k = size / 64
    lane, rung, head = (5.0, 4.5, 6.5) if icon else (4.0, 3.5, 6.0)
    body = [
        polyline([(LOGO_START * k, y * k), (end * k, y * k)], faded, lane * k, 1.0)
        for y, end in LOGO_LANES
    ]
    body += [
        polyline([(x * k, top * k), (x * k, (top + 16) * k)], accent, rung * k, 1.0)
        for x, top in LOGO_RUNGS
    ]
    body += [
        f'<circle cx="{end * k:.1f}" cy="{y * k:.1f}" r="{head * k:.1f}" fill="{accent}"/>'
        for y, end in LOGO_LANES
    ]
    return svg((size, size), "mip-concurrent", body)


def write_logos() -> None:
    for mode, pal in (("light", LIGHT), ("dark", DARK)):
        (HERE / f"logo-{mode}.svg").write_text(
            draw_logo(pal.accent, pal.faded, 128.0, icon=False)
        )
    (HERE / "favicon.svg").write_text(
        draw_logo(FAVICON_ACCENT, FAVICON_FADED, 64.0, icon=True)
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "race",
        type=Path,
        nargs="?",
        help="a race's output (mip-concurrent's stdout); without it, the logos alone",
    )
    parser.add_argument(
        "logs",
        type=Path,
        nargs="?",
        help="the race's --log-dir, for the seats' own marks",
    )
    args = parser.parse_args()
    write_logos()
    if args.race is None:
        return
    names, leads, run_time = read_race(args.race.read_text())
    seats = [
        read_seat(name, args.logs / f"worker_{w}.log" if args.logs else None)
        for w, name in enumerate(names)
    ]
    for mode, pal in (("light", LIGHT), ("dark", DARK)):
        (HERE / f"race-{mode}.svg").write_text(draw_figure(seats, leads, run_time, pal))
    leaders = sorted({lead.worker for lead in leads})
    print(
        f"{len(leads)} leads over {len(seats)} workers, held by "
        f"{', '.join(names[w] for w in leaders)}; "
        f"{sum(len(s.found) for s in seats)} own incumbents, "
        f"{sum(len(s.imported) for s in seats)} imports; time axis to "
        f"{fit(len(seats), run_time).t_end:g} s"
    )


if __name__ == "__main__":
    main()
