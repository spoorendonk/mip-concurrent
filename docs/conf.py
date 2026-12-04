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
from collections.abc import Iterable, Iterator
from pathlib import Path
from typing import Any, ClassVar

from pygments.lexers.shell import BashLexer
from pygments.token import (
    Comment,
    Keyword,
    Name,
    Operator,
    Punctuation,
    String,
    Text,
    Whitespace,
    _TokenType,
    is_token_subtype,
)
from sphinx.application import Sphinx

ROOT = Path(__file__).resolve().parent.parent


def _describe() -> str:
    """The version the site is built from, for the sidebar and llms.txt.

    On a release tag, the tag (v0.2.0); after one, the last tag, a "+" and
    git's 7-character short commit: v0.2.0+ (ef3532a); with no tag yet, main
    and the commit. The docs workflow checks out the full history, without
    which git knows no tags. With no git, pyproject.toml's version.
    """
    try:
        described = subprocess.run(
            [
                "git",
                "describe",
                "--tags",
                "--match",
                "v[0-9]*",
                "--always",
                "--abbrev=7",
            ],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        ).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        described = ""
    if after := re.fullmatch(r"(.+)-\d+-g([0-9a-f]+)", described):
        return f"{after[1]}+ ({after[2]})"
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
# The GitHub mark (Octicons' mark-github).
GITHUB_ICON = (
    '<svg stroke="currentColor" fill="currentColor" stroke-width="0" '
    'viewBox="0 0 16 16"><path fill-rule="evenodd" d="M8 0C3.58 0 0 '
    "3.58 0 8c0 3.54 2.29 6.53 5.47 7.59.4.07.55-.17.55-.38 "
    "0-.19-.01-.82-.01-1.49-2.01.37-2.53-.49-2.69-.94-.09-.23-.48-.94-.82-1.13"
    "-.28-.15-.68-.52-.01-.53.63-.01 1.08.58 1.23.82.72 1.21 1.87.87 "
    "2.33.66.07-.52.28-.87.51-1.07-1.78-.2-3.64-.89-3.64-3.95 "
    "0-.87.31-1.59.82-2.15-.08-.2-.36-1.02.08-2.12 0 0 .67-.21 "
    "2.2.82.64-.18 1.32-.27 2-.27.68 0 1.36.09 2 .27 1.53-1.04 "
    "2.2-.82 2.2-.82.44 1.1.16 1.92.08 2.12.51.56.82 1.27.82 2.15 "
    "0 3.07-1.87 3.75-3.65 3.95.29.25.54.73.54 1.48 0 1.07-.01 "
    "1.93-.01 2.2 0 .21.15.46.55.38A8.013 8.013 0 0 0 16 8c0-4.42"
    '-3.58-8-8-8z"></path></svg>'
)
GITHUB_URL = "https://github.com/spoorendonk/mip-concurrent"
# The author's other projects, the Code page of spoorendonk.dk, behind an
# outward arrow: the link leaves this site.
RELATED_URL = "https://spoorendonk.dk/code/"
RELATED_ICON = (
    '<svg fill="none" stroke="currentColor" stroke-width="1.3" stroke-linecap="round"'
    ' stroke-linejoin="round" viewBox="0 0 16 16"><path d="M5 3h8v8M13 3 3 13"></path></svg>'
)
# The links to the repository and to the other projects, at the top of the
# sidebar on every page. The list is Furo's own (`sidebars` in its
# theme.conf), with sidebar/github.html and sidebar/related-work.html added
# under the logo and version.
templates_path = ["_templates"]
html_context = {
    "github_url": GITHUB_URL,
    "github_icon": GITHUB_ICON,
    "related_url": RELATED_URL,
    "related_icon": RELATED_ICON,
}
html_sidebars = {
    "**": [
        "sidebar/brand.html",
        "sidebar/github.html",
        "sidebar/related-work.html",
        "sidebar/search.html",
        "sidebar/scroll-start.html",
        "sidebar/navigation.html",
        "sidebar/ethical-ads.html",
        "sidebar/scroll-end.html",
        "sidebar/variant-selector.html",
    ]
}
html_theme_options = {
    # The same links in the footer: a phone shows the sidebar only once it is
    # opened.
    "footer_icons": [
        {"name": "GitHub", "url": GITHUB_URL, "html": GITHUB_ICON, "class": ""},
        {"name": "Related work", "url": RELATED_URL, "html": RELATED_ICON, "class": ""},
    ],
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


# cptp's (docs/conf.py), shared by the public repos' sites.
class _CommandState:
    """Where CommandBashLexer is in a command line, token by token."""

    STARTS: ClassVar[frozenset[str]] = frozenset(
        {"&&", "||", ";", "|", "&", "(", "{", "do", "then", "else", "elif"}
        | {"if", "while", "until", "!"}
    )
    FLAG = re.compile(r"--?[A-Za-z][\w.-]*")
    NAME = re.compile(r"[A-Za-z_]\w*")

    def __init__(self) -> None:
        self.start = True  # the next word is a command
        self.assigning = False  # in a leading VAR=value, the command after it
        self.outer: list[bool] = []  # `assigning` outside each open $( or backtick
        self.backtick = False

    def mark(self, token: _TokenType, value: str) -> _TokenType:
        """The token to show for BashLexer's `token`."""
        if is_token_subtype(token, Whitespace) or is_token_subtype(token, Comment):
            self.start = self.start or "\n" in value
            self.assigning = False  # a blank ends VAR=value; `start` is still set
        elif self._nest(token, value):
            pass
        elif value in self.STARTS and token in (Operator, Punctuation, Keyword):
            self.start, self.assigning = True, False
        elif self.assigning:
            pass
        elif self.start and token is Name.Variable and self.NAME.fullmatch(value):
            self.assigning = True  # VAR=value: still before the command
        elif self.start:
            self.start = False
            return Name.Function if token is Text else token
        elif token is Text and self.FLAG.fullmatch(value):
            return Name.Attribute
        return token

    def _nest(self, token: _TokenType, value: str) -> bool:
        """Open or close a `$(...)` or backtick substitution, else False."""
        opens = (token is Keyword and value == "$(") or (
            token is String.Backtick and not self.backtick
        )
        closes = (token is Keyword and value == ")" and bool(self.outer)) or (
            token is String.Backtick and self.backtick
        )
        if token is String.Backtick:
            self.backtick = not self.backtick
        if opens:
            self.outer.append(self.assigning)
            self.start, self.assigning = True, False
        elif closes:
            # A command follows only a substitution inside an assignment.
            self.start = self.assigning = self.outer.pop() if self.outer else False
        return opens or closes


class CommandBashLexer(BashLexer):
    """Pygments' bash lexer, also marking command names and options.

    The command at the start of each command (after a newline, `;`, `|`,
    `&&`, `||`, `do`, `then` ..., after leading `VAR=value` assignments, and
    inside `$(...)` and backticks) becomes Name.Function, and a word such as
    `--flag` or `-f` Name.Attribute; everything else, text and offsets
    included, is BashLexer's. Registered as `bash` in setup().
    """

    name = "Bash (commands)"

    def get_tokens_unprocessed(
        self, text: str, stack: Iterable[str] = ("root",)
    ) -> Iterator[tuple[int, _TokenType, str]]:
        state = _CommandState()
        for index, token, value in super().get_tokens_unprocessed(text, stack):
            yield index, state.mark(token, value), value


def setup(app: Sphinx) -> None:
    app.connect("html-page-context", _describe_landing_page, priority=400)
    app.add_lexer("bash", CommandBashLexer)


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
# llms-full.txt concatenates the page sources, where the README's MyST include
# stays unexpanded: append it.
llms_txt_code_files = ["+:../README.md"]
# For the same reason llms.txt links the rendered pages, not their sources.
llms_txt_uri_template = "{base_url}{docname}.html"
