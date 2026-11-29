"""Draw the docs site's race figure, logo and favicon from a short race.

Run it from the repository root, with INSTANCE downloaded from MIPLIB 2017,
the wheel the test build builds (`build/python/dist`) and the `figures` group:

    curl -fLO https://miplib.zib.de/WebData/instances/nexp-150-20-8-5.mps.gz
    uv run --only-group figures --with build/python/dist/mip_concurrent-*.whl \\
        python docs/figures/make_race.py nexp-150-20-8-5.mps.gz

It races the built-in portfolio's first THREADS entries (all HiGHS seats) on
it through `mip_concurrent.solve`, and reads each seat's log (`log_dir`): every display line with a source letter is
a new incumbent of that seat, `X` (HiGHS's user solution) one it imported
from the race's pool. It writes, next to itself, `race-light.svg` and
`race-dark.svg` (the landing page's figure, one per Furo colour mode: each
seat's best objective over time, imports marked, the race's best drawn
thick), `logo-light.svg` and `logo-dark.svg` (the sidebar logo: the figure's
race's best, stylised as the fixed LOGO_STEPS, so not drawn from the run),
`favicon.svg`, and `race-card.png` (the light
figure on a white card, the image a link to the site shows on LinkedIn and
elsewhere, which do not render SVG). The docs build uses the committed files
and never runs this script; the captions in docs/index.md describe them.

A race is not deterministic, so every run draws a slightly different figure.
It assumes what INSTANCE gives: a minimisation, and display lines whose node
and queue counts HiGHS prints as plain numbers.
Each seat's log times run from its own start, and the seats start together
to within milliseconds, so the figure puts them on one clock.
"""

import argparse
import math
import re
import tempfile
from dataclasses import dataclass
from pathlib import Path

import mip_concurrent
from PIL import Image, ImageColor, ImageDraw

HERE = Path(__file__).resolve().parent
# A MIPLIB 2017 network design instance on the smoke list: every seat finds
# a first solution within a fraction of a second, and the pool carries the
# better ones from seat to seat for the next few seconds.
INSTANCE = "nexp-150-20-8-5"
# The built-in portfolio's first eight entries are HiGHS seats, each with a
# log; the ninth and tenth are a LocalMIP and an LNS worker, which write none.
THREADS = 8
TIME_LIMIT = 10.0

FIGURE_SIZE = (640.0, 360.0)
# Plot area insets: left, right, top, bottom (room for the tick labels).
INSETS = (56.0, 16.0, 12.0, 40.0)
# The link-preview card: LinkedIn's 1.91:1 image, drawn SUPERSAMPLE times
# larger and scaled down, so that its edges are smooth.
CARD_SIZE = (1200, 627)
CARD_MARGIN = 48.0
CARD_BACKGROUND = "#ffffff"
SUPERSAMPLE = 4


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


@dataclass(frozen=True)
class Event:
    """A new incumbent of one seat: when, its objective, and whether imported."""

    time: float
    objective: float
    imported: bool


# A display line with a source letter: `Src Proc InQueue Leaves Expl% BestBound
# BestSol Gap Cuts InLp Confl LpIters Time`.
DISPLAY = re.compile(r"^ ([A-Za-z]) +\d+ +\d+ +\d+ +[\d.]+% +\S+ +(\S+) +.* ([\d.]+)s$")


def read_events(log: Path) -> list[Event]:
    """Every new incumbent one seat's HiGHS log reports, in order."""
    events = []
    for line in log.read_text().splitlines():
        if match := DISPLAY.match(line):
            events.append(Event(float(match[3]), float(match[2]), match[1] == "X"))
    return events


def race(model: Path, log_dir: Path) -> tuple[mip_concurrent.Result, list[list[Event]]]:
    result = mip_concurrent.solve(
        model, time_limit=TIME_LIMIT, threads=THREADS, log_dir=str(log_dir)
    )
    seats = [read_events(log_dir / f"worker_{w.worker}.log") for w in result.workers]
    return result, seats


def race_best(seats: list[list[Event]]) -> list[Event]:
    """The race's best objective over time: each seat's own finds that beat it."""
    best: list[Event] = []
    for event in sorted(
        (e for s in seats for e in s if not e.imported), key=lambda e: e.time
    ):
        if not best or event.objective < best[-1].objective:
            best.append(event)
    return best


def nice_step(span: float, most: int) -> float:
    """The smallest 1, 2 or 5 times a power of ten giving at most `most` steps."""
    step = 10.0 ** math.floor(math.log10(span / most))
    for factor in (1, 2, 5, 10):
        if span / (step * factor) <= most:
            return step * factor
    return step * 10


@dataclass(frozen=True)
class Axes:
    """Maps (seconds, objective) onto a canvas: the plot area and its ranges."""

    left: float
    top: float
    width: float
    height: float
    t_end: float
    low: float
    high: float

    def __call__(self, t: float, v: float) -> tuple[float, float]:
        return (
            self.left + t / self.t_end * self.width,
            self.top + (self.high - v) / (self.high - self.low) * self.height,
        )


def fit(
    seats: list[list[Event]], size: tuple[float, float], insets: tuple[float, ...]
) -> Axes:
    """The axes holding every event, with a little room above and below."""
    events = [e for s in seats for e in s]
    last = max(e.time for e in events)
    t_end = nice_step(last, 6) * math.ceil(last / nice_step(last, 6) + 0.5)
    low = min(e.objective for e in events)
    high = max(e.objective for e in events)
    pad = 0.04 * (high - low)
    left, right, top, bottom = insets
    width, height = size[0] - left - right, size[1] - top - bottom
    return Axes(left, top, width, height, t_end, low - pad, high + pad)


def steps(axes: Axes, events: list[Event]) -> list[tuple[float, float]]:
    """A step line through the events, held to the end of the time axis."""
    points: list[tuple[float, float]] = []
    previous = events[0].objective
    for event in events:
        if points:
            points.append(axes(event.time, previous))
        points.append(axes(event.time, event.objective))
        previous = event.objective
    points.append(axes(axes.t_end, previous))
    return points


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


# The figure's marks, on its FIGURE_SIZE canvas; the card scales them.
SEAT_WIDTH = 1.25
SEAT_OPACITY = 0.7
BEST_WIDTH = 5.0
BEST_OPACITY = 0.35
FOUND_RADIUS = 2.25
IMPORT_RADIUS = 3.75
IMPORT_STROKE = 1.5
FONT = 'font-family="system-ui, -apple-system, Segoe UI, sans-serif" font-size="11"'


def axis_marks(axes: Axes, pal: Palette) -> list[str]:
    """The two axes, their ticks and labels, in the faded colour."""
    x0, y0 = axes.left, axes.top + axes.height
    body = [
        (
            f'<path d="M{x0:.1f},{axes.top:.1f} V{y0:.1f} H{x0 + axes.width:.1f}" '
            f'fill="none" stroke="{pal.faded}" stroke-width="1"/>'
        )
    ]
    t_step = nice_step(axes.t_end, 6)
    # Ticks up to the axis's end, which need not fall on one (3.5 s, steps of 1).
    for i in range(math.floor(axes.t_end / t_step + 1e-9) + 1):
        x, _ = axes(i * t_step, axes.low)
        body.append(
            f'<path d="M{x:.1f},{y0:.1f} v4" stroke="{pal.faded}" stroke-width="1"/>'
        )
        body.append(
            f'<text x="{x:.1f}" y="{y0 + 16:.1f}" fill="{pal.ink}" {FONT} '
            f'text-anchor="middle">{i * t_step:g}</text>'
        )
    v_step = nice_step(axes.high - axes.low, 5)
    v = math.ceil(axes.low / v_step) * v_step
    while v <= axes.high:
        _, y = axes(0.0, v)
        body.append(
            f'<path d="M{x0:.1f},{y:.1f} h-4" stroke="{pal.faded}" stroke-width="1"/>'
        )
        body.append(
            f'<text x="{x0 - 7:.1f}" y="{y + 4:.1f}" fill="{pal.ink}" {FONT} '
            f'text-anchor="end">{v:g}</text>'
        )
        v += v_step
    body.append(
        f'<text x="{x0 + axes.width / 2:.1f}" y="{y0 + 34:.1f}" fill="{pal.ink}" {FONT} '
        f'text-anchor="middle">seconds</text>'
    )
    mid = axes.top + axes.height / 2
    body.append(
        f'<text x="14" y="{mid:.1f}" fill="{pal.ink}" {FONT} text-anchor="middle" '
        f'transform="rotate(-90 14 {mid:.1f})">best objective</text>'
    )
    return body


def draw_figure(seats: list[list[Event]], pal: Palette) -> str:
    """Each seat's step line and incumbents, over the race's best."""
    axes = fit(seats, FIGURE_SIZE, INSETS)
    body = axis_marks(axes, pal)
    body.append(
        polyline(steps(axes, race_best(seats)), pal.accent, BEST_WIDTH, BEST_OPACITY)
    )
    body += [
        polyline(steps(axes, s), pal.faded, SEAT_WIDTH, SEAT_OPACITY)
        for s in seats
        if s
    ]
    for seat in seats:
        for e in seat:
            x, y = axes(e.time, e.objective)
            if e.imported:
                body.append(
                    f'<circle cx="{x:.1f}" cy="{y:.1f}" r="{IMPORT_RADIUS}" fill="none" '
                    f'stroke="{pal.accent}" stroke-width="{IMPORT_STROKE}"/>'
                )
            else:
                body.append(
                    f'<circle cx="{x:.1f}" cy="{y:.1f}" r="{FOUND_RADIUS}" fill="{pal.faded}"/>'
                )
    return svg(FIGURE_SIZE, f"A race of {len(seats)} HiGHS seats on {INSTANCE}", body)


def draw_card(seats: list[list[Event]], pal: Palette) -> Image.Image:
    """The figure's lines and marks as a CARD_SIZE PNG on CARD_BACKGROUND, without text."""
    width, height = (side * SUPERSAMPLE for side in CARD_SIZE)
    margin = CARD_MARGIN * SUPERSAMPLE
    axes = fit(seats, (width, height), (margin, margin, margin, margin))
    unit = axes.width / (FIGURE_SIZE[0] - INSETS[0] - INSETS[1])

    image = Image.new("RGB", (width, height), CARD_BACKGROUND)
    # RGBA drawing on an RGB image blends, as the SVG's opacities do.
    draw = ImageDraw.Draw(image, "RGBA")

    def rgba(color: str, opacity: float = 1.0) -> tuple[int, int, int, int]:
        return (*ImageColor.getrgb(color)[:3], round(255 * opacity))

    x0, y0 = axes.left, axes.top + axes.height
    draw.line(
        [(x0, axes.top), (x0, y0), (x0 + axes.width, y0)],
        fill=rgba(pal.faded),
        width=round(unit),
    )
    best = steps(axes, race_best(seats))
    draw.line(
        best,
        fill=rgba(pal.accent, BEST_OPACITY),
        width=round(BEST_WIDTH * unit),
        joint="curve",
    )
    for seat in seats:
        if seat:
            draw.line(
                steps(axes, seat),
                fill=rgba(pal.faded, SEAT_OPACITY),
                width=round(SEAT_WIDTH * unit),
            )
    for seat in seats:
        for e in seat:
            x, y = axes(e.time, e.objective)
            r = (IMPORT_RADIUS if e.imported else FOUND_RADIUS) * unit
            if e.imported:
                draw.ellipse(
                    (x - r, y - r, x + r, y + r),
                    outline=rgba(pal.accent),
                    width=round(IMPORT_STROKE * unit),
                )
            else:
                draw.ellipse((x - r, y - r, x + r, y + r), fill=rgba(pal.faded))
    return image.resize(CARD_SIZE, Image.Resampling.LANCZOS)


# The race's best as the figure draws it, in a unit square: falling in ever
# smaller steps, each held longer, as a primal bound does.
LOGO_STEPS = [(0.0, 0.0), (0.12, 0.0), (0.12, 0.6), (0.4, 0.6), (0.4, 1.0), (0.7, 1.0)]


def draw_logo(color: str, size: float, icon: bool) -> str:
    """The race's best, from LOGO_STEPS, ending in the figure's import mark.

    The drawing is centred on a square canvas. An `icon` has strokes heavy
    enough to read at 16 pixels.
    """
    line = size / (7 if icon else 10)
    ring = size / (7 if icon else 8.5)
    # The drawing's extent, strokes included, for a step span of `span`: the
    # steps, then the ring to the right of their end, centred on it.
    room = size - 2 * line
    span = (room - 2 * ring) / LOGO_STEPS[-1][0]
    span = min(span, room - ring)
    width = LOGO_STEPS[-1][0] * span + 2 * ring
    height = span + ring
    left = (size - width) / 2
    top = (size - height) / 2
    points = [(left + x * span, top + y * span) for x, y in LOGO_STEPS]
    x, y = points[-1]
    body = [
        polyline(points, color, line, 1.0),
        (
            f'<circle cx="{x + ring:.1f}" cy="{y:.1f}" r="{ring:.1f}" fill="none" '
            f'stroke="{color}" stroke-width="{line * 0.8:.1f}"/>'
        ),
    ]
    return svg((size, size), "mip-concurrent", body)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("model", type=Path, help=f"MIPLIB 2017's {INSTANCE}.mps.gz")
    model = parser.parse_args().model
    # docs/index.md's captions name the instance.
    if not model.name.startswith(f"{INSTANCE}.mps"):
        raise SystemExit(f"{model}: the figure is drawn from {INSTANCE}")
    with tempfile.TemporaryDirectory() as tmp:
        result, seats = race(model, Path(tmp))
    if sum(e.imported for s in seats for e in s) == 0:
        raise SystemExit(f"{INSTANCE}: no seat imported a solution, nothing to draw")

    for mode, pal in (("light", LIGHT), ("dark", DARK)):
        (HERE / f"race-{mode}.svg").write_text(draw_figure(seats, pal))
        (HERE / f"logo-{mode}.svg").write_text(draw_logo(pal.accent, 128.0, icon=False))
    (HERE / "favicon.svg").write_text(draw_logo(FAVICON_ACCENT, 64.0, icon=True))
    draw_card(seats, LIGHT).save(HERE / "race-card.png", optimize=True)
    axes = fit(seats, FIGURE_SIZE, INSETS)
    print(
        f"{INSTANCE}: {result.status}, objective {result.objective:g}, "
        f"{sum(e.imported for s in seats for e in s)} imports over {len(seats)} seats, "
        f"time axis to {axes.t_end:g} s"
    )


if __name__ == "__main__":
    main()
