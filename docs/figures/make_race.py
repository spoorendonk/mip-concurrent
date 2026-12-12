"""Draw the docs site's race figure, logo and favicon.

The figure is one race as its workers ran it: a lane per worker, faint for
one that never led, the race's lead as a thick band passing from lane to
lane, and an orange dot wherever a worker found a new best for the whole
race, sized by how much it improved on the one before, so that a real
overtake stands out from a last-digit polish. Time runs on a log scale,
which gives the opening seconds, where a first solution is shared and
improved, room beside the long end of the race. All of it comes from what
`mip-concurrent` prints: the live table's incumbent rows (`<letter> <s>
<objective> <dual bound> <gap> <nodes> <worker> <seat>`, one per new best of
the pool) and the worker table.
The seats' logs would add their own finds that never led and their imports
of the race's bests, which say little and are left out. The committed figure
is one race on INSTANCE, downloaded from MIPLIB 2017, from the repository
root:

    curl -fLO https://miplib.zib.de/WebData/instances/momentum1.mps.gz
    build/mip-concurrent momentum1.mps.gz --threads 16 --time-limit 600 > race.log
    python3 docs/figures/make_race.py race.log momentum1

The second argument names the race's model and must be INSTANCE: the
figure's title and the captions name it.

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
import itertools
import math
import re
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
# The race the captions describe: MIPLIB 2017's momentum1 at 16 threads and
# 600 s, from the hard run, where the lead passes between HiGHS seats, LNS
# and LocalMIP workers for nine minutes.
INSTANCE = "momentum1"

FIGURE_SIZE = (640.0, 360.0)
# Plot area insets: left, right, top, bottom (room for the lanes' title and
# the worker names, and for the time axis). make_card.py's FIGURE_VIEW and
# LANES_MID are taken from these and FIGURE_SIZE: change them together.
INSETS = (128.0, 16.0, 8.0, 40.0)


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
    """A new best of the race: when, its objective, and which worker found it."""

    time: float
    objective: float
    worker: int


WORKER_ROW = re.compile(r"^ +(\d+)  (\S+) ")
RUN_TIME = re.compile(r"^time +([\d.]+)$")
INCUMBENT = re.compile(r"^[A-Za-z*] +([\d.]+) +(\S+) +\S+ +\S+ +\S+ +(\d+) +\S")


def read_race(text: str) -> tuple[list[str], list[Lead], float]:
    """The workers' seats, in worker order, the race's leads, in order, and
    its run time."""
    seats: dict[int, str] = {}
    leads = []
    run_time: float | None = None
    for line in text.splitlines():
        if match := WORKER_ROW.match(line):
            seats[int(match[1])] = match[2]
        elif match := RUN_TIME.match(line):
            run_time = float(match[1])
        elif match := INCUMBENT.match(line):
            leads.append(Lead(float(match[1]), float(match[2]), int(match[3])))
    if not seats or sorted(seats) != list(range(len(seats))):
        raise SystemExit("no worker table in the race's output")
    if not leads:
        raise SystemExit("no incumbent rows in the race's output: nothing to draw")
    if any(lead.worker >= len(seats) for lead in leads):
        raise SystemExit(
            "an incumbent row names a worker the worker table does not list"
        )
    if run_time is None:
        raise SystemExit("no `time` line in the race's output")
    return [seats[w] for w in range(len(seats))], leads, run_time


@dataclass(frozen=True)
class Lanes:
    """Maps (seconds, worker) onto a canvas: one lane per worker, top to
    bottom, and time on a log scale from t_start to t_end."""

    left: float
    top: float
    width: float
    height: float
    t_start: float
    t_end: float
    workers: int

    def x(self, t: float) -> float:
        span = math.log(self.t_end / self.t_start)
        t = min(max(t, self.t_start), self.t_end)
        return self.left + math.log(t / self.t_start) / span * self.width

    def y(self, worker: int) -> float:
        return self.top + (worker + 0.5) * self.height / self.workers

    def ticks(self) -> list[float]:
        """1, 3, 10, 30, ... times t_start below t_end, and t_end itself
        unless it would crowd the last of those (within a factor 1.5: 300
        and 600 are apart enough, 30 and 40 not)."""
        ticks = []
        decade = self.t_start
        while decade < self.t_end:
            ticks += [t for t in (decade, 3 * decade) if t < self.t_end]
            decade *= 10
        if self.t_end / ticks[-1] >= 1.5:
            ticks.append(self.t_end)
        return ticks


def fit(workers: int, leads: list[Lead], run_time: float) -> Lanes:
    """The lanes on FIGURE_SIZE: time from the power of ten below the first
    lead, which the log scale needs above zero (10 s for a first lead at
    30 s; a lead the trace prints at 0.000 s counts as 1 ms), to the race's
    run time rounded up to two significant digits, past a fifth of the last
    one, which a stop under load can overrun (600 for 600.2 or 601.9, 3600
    for 3600, 45 for 44.9). x() holds a lead in that fifth at the end."""
    unit = 10.0 ** (math.floor(math.log10(max(run_time, 1e-3))) - 1)
    t_end = unit * max(1, math.ceil(run_time / unit - 0.2))
    t_start = 10.0 ** math.floor(math.log10(max(leads[0].time, 1e-3)))
    while t_start >= t_end:
        t_start /= 10
    left, right, top, bottom = INSETS
    width, height = FIGURE_SIZE[0] - left - right, FIGURE_SIZE[1] - top - bottom
    return Lanes(left, top, width, height, t_start, t_end, workers)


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


# The figure's marks, on its FIGURE_SIZE canvas. A lane whose worker never
# led is drawn fainter: still a racer, but not part of the story.
LANE_WIDTH = 1.25
LANE_OPACITY = 0.7
IDLE_LANE_OPACITY = 0.25
LEAD_WIDTH = 6.0
LEAD_OPACITY = 0.3
# A lead's dot grows with its improvement on the previous best, relative to
# the objective, on a log scale from GAIN_MIN (or less: a last-digit polish)
# to GAIN_MAX (or more); the first lead, with nothing before it, is drawn
# at the largest.
LEAD_RADIUS = (1.5, 7.0)
GAIN_MIN = 1e-9
GAIN_MAX = 1e-1
FONT = 'font-family="system-ui, -apple-system, Segoe UI, sans-serif" font-size="11"'


def lead_radius(gain: float | None) -> float:
    """A lead dot's radius for its relative improvement (None: the first)."""
    small, large = LEAD_RADIUS
    if gain is None:
        return large
    span = math.log10(GAIN_MAX / GAIN_MIN)
    share = math.log10(max(gain, GAIN_MIN) / GAIN_MIN) / span
    return small + (large - small) * min(share, 1.0)


def axis_marks(lanes: Lanes, seats: list[str], pal: Palette) -> list[str]:
    """The time axis, its ticks and labels, and each lane's seat name."""
    y0 = lanes.top + lanes.height
    body = [
        (
            f'<path d="M{lanes.left:.1f},{y0:.1f} H{lanes.left + lanes.width:.1f}" '
            f'fill="none" stroke="{pal.faded}" stroke-width="1"/>'
        )
    ]
    for t in lanes.ticks():
        x = lanes.x(t)
        body.append(
            f'<path d="M{x:.1f},{y0:.1f} v4" stroke="{pal.faded}" stroke-width="1"/>'
        )
        body.append(
            f'<text x="{x:.1f}" y="{y0 + 16:.1f}" fill="{pal.ink}" {FONT} '
            f'text-anchor="middle">{t:g}</text>'
        )
    body.append(
        f'<text x="{lanes.left + lanes.width / 2:.1f}" y="{y0 + 34:.1f}" fill="{pal.ink}" '
        f'{FONT} text-anchor="middle">seconds (log scale)</text>'
    )
    # The lanes' title, turned to run up the left edge beside the seat names.
    mid = lanes.top + lanes.height / 2
    body.append(
        f'<text x="12" y="{mid:.1f}" fill="{pal.ink}" {FONT} text-anchor="middle" '
        f'transform="rotate(-90 12 {mid:.1f})">workers</text>'
    )
    body += [
        f'<text x="{lanes.left - 10:.1f}" y="{lanes.y(w) + 4:.1f}" fill="{pal.ink}" {FONT} '
        f'text-anchor="end">{seat}</text>'
        for w, seat in enumerate(seats)
    ]
    return body


def draw_figure(
    seats: list[str], leads: list[Lead], run_time: float, pal: Palette
) -> str:
    """A lane per worker, the race's lead along the leader's lane until
    another finds better, and a dot where each new best was found, sized by
    how much it improved on the one before."""
    lanes = fit(len(seats), leads, run_time)
    leaders = {lead.worker for lead in leads}
    body = axis_marks(lanes, seats, pal)
    body += [
        polyline(
            [(lanes.x(lanes.t_start), lanes.y(w)), (lanes.x(lanes.t_end), lanes.y(w))],
            pal.faded,
            LANE_WIDTH,
            LANE_OPACITY if w in leaders else IDLE_LANE_OPACITY,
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
    gains = [None] + [
        abs(prev.objective - lead.objective) / max(1.0, abs(lead.objective))
        for prev, lead in itertools.pairwise(leads)
    ]
    body += [
        f'<circle cx="{lanes.x(lead.time):.1f}" cy="{lanes.y(lead.worker):.1f}" '
        f'r="{lead_radius(gain):.2f}" fill="{pal.accent}"/>'
        for lead, gain in zip(leads, gains)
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
        "instance",
        nargs="?",
        help=f"the model the race solved, which must be {INSTANCE}",
    )
    args = parser.parse_args()
    if args.race is not None and args.instance != INSTANCE:
        parser.error(
            f"the captions describe a race on {INSTANCE}; name it as the second "
            f"argument, or change INSTANCE and the captions together"
        )
    write_logos()
    if args.race is None:
        return
    names, leads, run_time = read_race(args.race.read_text())
    for mode, pal in (("light", LIGHT), ("dark", DARK)):
        (HERE / f"race-{mode}.svg").write_text(draw_figure(names, leads, run_time, pal))
    leaders = sorted({lead.worker for lead in leads})
    lanes = fit(len(names), leads, run_time)
    print(
        f"{len(leads)} leads over {len(names)} workers, held by "
        f"{', '.join(names[w] for w in leaders)}; time axis "
        f"{lanes.t_start:g} to {lanes.t_end:g} s"
    )


if __name__ == "__main__":
    main()
