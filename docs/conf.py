"""Sphinx configuration for the mip-concurrent documentation site.

Build it from the repository root:

    uv run --only-group docs sphinx-build -W -b html docs build/docs/html

The ctest test docs_build runs the same build, `-W` included, when .venv holds
the `docs` dependency group.
"""

import html
import re
import struct
import subprocess
from pathlib import Path
from typing import Any

from sphinx.application import Sphinx

ROOT = Path(__file__).resolve().parent.parent


def _describe() -> str:
    """The version the site is built from, for the sidebar and llms.txt.

    A tag deploy names its tag (v0.3.0); a build from main names the tag it
    follows and its commit: main (after v0.2.0, abc1234). The docs workflow
    checks out the full history, without which git knows no tags. With no git,
    pyproject.toml's version.
    """
    try:
        described = subprocess.run(
            ["git", "describe", "--tags", "--match", "v[0-9]*", "--always"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        ).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        described = ""
    if after := re.fullmatch(r"(.+)-\d+-g([0-9a-f]+)", described):
        return f"main (after {after[1]}, {after[2]})"
    if re.fullmatch(r"[0-9a-f]+", described):  # no tag in the history
        return f"main ({described})"
    if described:
        return described
    pyproject = (ROOT / "pyproject.toml").read_text()
    number = re.search(r'^version = "([0-9.]+)"', pyproject, re.MULTILINE)
    return f"v{number[1]}" if number else "unknown version"


project = "mip-concurrent"
author = "Simon Spoorendonk"
copyright = "2026, Simon Spoorendonk"
release = _describe()
# The short form: the release's number, or that of the tag main follows.
_number = re.search(r"\d+\.\d+\.\d+", release)
version = _number[0] if _number else release

extensions = [
    "myst_parser",
    "sphinx.ext.napoleon",
    "autoapi.extension",
    "sphinx_llms_txt",
    "sphinxext.opengraph",
]

html_theme = "furo"
# Furo shows it in the sidebar, under the logo.
html_title = f"mip-concurrent {release}"
html_baseurl = "https://spoorendonk.dk/mip-concurrent/"

# The site's identity: an accent colour, and a logo and favicon cut from the
# landing page's figure. figures/make_race.py draws the figure and the logos
# in these colours, and the favicon in FAVICON_ACCENT, an orange between them;
# figures/make_card.py paints the link cards' panel in ACCENT_LIGHT. Change
# them there too.
ACCENT_LIGHT = "#c2410c"
ACCENT_DARK = "#fb923c"
html_theme_options = {
    "light_css_variables": {
        "color-brand-primary": ACCENT_LIGHT,
        "color-brand-content": ACCENT_LIGHT,
    },
    "dark_css_variables": {
        "color-brand-primary": ACCENT_DARK,
        "color-brand-content": ACCENT_DARK,
    },
    "light_logo": "logo-light.svg",
    "dark_logo": "logo-dark.svg",
}
# The logos and the link-preview card are named one by one, so that _static
# gets no copy of the script.
html_static_path = [
    "figures/logo-light.svg",
    "figures/logo-dark.svg",
    "figures/race-card.png",
]
html_favicon = "figures/favicon.svg"

# The site in a sentence: the landing page's description in link previews and
# search results, and llms.txt's summary.
SUMMARY = (
    "mip-concurrent races diversified HiGHS solvers on one MIP model, exchanging "
    "solutions and variable bounds through shared pools while local search and LNS "
    "workers improve the pooled solutions: a command-line solver and a Python module."
)

# Open Graph tags, so that a link to the site shows a card on LinkedIn and
# elsewhere. The image is a PNG, as they render no SVG; figures/make_card.py
# draws it, and its size is read from its PNG header.
CARD = ROOT / "docs" / "figures" / "race-card.png"
CARD_WIDTH, CARD_HEIGHT = struct.unpack(">II", CARD.read_bytes()[16:24])
ogp_site_url = html_baseurl
ogp_site_name = "mip-concurrent"
ogp_image = "_static/race-card.png"
# The card is the name, the subtitle and the links beside the landing figure.
ogp_image_alt = (
    "mip-concurrent: concurrent mixed-integer programming solver, beside a race "
    "of eight HiGHS seats on one MIP: each seat's best objective over time, "
    "falling in steps as the seats import each other's solutions."
)
# The card is the committed PNG; no generated social cards (they need matplotlib).
ogp_social_cards = {"enable": False}
ogp_custom_meta_tags = (
    f'<meta property="og:image:width" content="{CARD_WIDTH}" />',
    f'<meta property="og:image:height" content="{CARD_HEIGHT}" />',
    '<meta name="twitter:card" content="summary_large_image" />',
)


def _describe_landing_page(
    app: Sphinx, pagename: str, templatename: str, context: dict[str, Any], doctree: Any
) -> None:
    """Give the root page SUMMARY as its description, and the site's URL.

    Runs before sphinxext-opengraph's handler, which reads the page's metadata
    for og: overrides and adds no description meta tag where one exists. The
    canonical link (`pageurl`) names the root too, as og:url does.
    """
    if pagename != app.config.root_doc:
        return
    context["pageurl"] = html_baseurl
    context["meta"] = {
        **(context.get("meta") or {}),
        "og:description": SUMMARY,
        "og:url": html_baseurl,
    }
    context["metatags"] += (
        f'<meta name="description" content="{html.escape(SUMMARY)}" />\n'
    )


def setup(app: Sphinx) -> None:
    app.connect("html-page-context", _describe_landing_page, priority=400)


myst_enable_extensions = ["dollarmath", "amsmath"]
myst_heading_anchors = 3

# Read statically from the committed sources and stub: the docs build does
# not compile the extension. The private `_core` it wraps is left out.
autoapi_dirs = [str(ROOT / "python" / "mip_concurrent")]
autoapi_file_patterns = ["*.pyi", "*.py"]
autoapi_options = [
    "members",
    "undoc-members",
    "show-module-summary",
    "imported-members",
]
autoapi_add_toctree_entry = False

llms_txt_summary = f"{SUMMARY} This is the documentation of mip-concurrent {release}."
# llms-full.txt concatenates the page sources, where the MyST includes stay
# unexpanded: append what they render.
llms_txt_code_files = ["+:../README.md", "+:../bench/README.md"]
# For the same reason llms.txt links the rendered pages, not their sources.
llms_txt_uri_template = "{base_url}{docname}.html"
