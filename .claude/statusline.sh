#!/bin/sh
# wcp: claude/statusline.sh base=9cc90e9efbec
# Claude Code's status line for this project.
#
# A real file in this repository, like the git hooks. `wcp init` copied it here
# from the copy wcp carries; the `# wcp:` line above records which copy, so
# `wcp doctor` can tell a file you edited from one wcp has since moved on from.
# `.claude/settings.json` runs it as `sh "${CLAUDE_PROJECT_DIR:-.}/.claude/statusline.sh"`.
#
# With wcp on PATH this is `wcp statusline`, stdin and all, so wcp's full line
# is the default. Without it — a collaborator's clone, a CI box, a fresh
# machine — it prints what plain sh can read off the session JSON: `dir:`,
# `session:` and `ctx:`, labelled and coloured as wcp's line labels and colours
# them. POSIX sh, sed and tr only. A field it cannot read costs its segment,
# never an error.

if command -v wcp >/dev/null 2>&1; then
	exec wcp statusline
fi

esc=$(printf '\033')
DIM="$esc[2m"
RESET="$esc[00m"
BLUE="$esc[01;34m"
CYAN="$esc[00;36m"
GREEN="$esc[00;32m"
YELLOW="$esc[01;33m"
RED="$esc[01;31m"
GREY="$esc[00;37m"
SEPARATOR=" $GREY|$RESET "

# Context remaining at or below these turns amber, then red.
CONTEXT_WARN=40
CONTEXT_ALERT=20

# A terminal is not a payload: run by hand, this must not wait for a Ctrl-D.
# JSON escapes the newlines inside its strings, so one line loses nothing.
# A NUL goes too: no JSON carries one, and a shell drops it noisily.
if [ -t 0 ]; then
	json=
else
	json=$(tr '\n\r\t\000' '    ')
fi

# The value after the first `"$1":` when the ERE $2 (its value in group 1)
# matches it. Prints nothing otherwise: a null or a value of another type
# costs the segment, as it does in wcp, rather than a later `"$1":` nested
# somewhere else being read in its place. `"$1"` with no colon after it is the
# same text as a string value, not the key, and is passed over.
value() {
	rest=$json
	while :; do
		case $rest in
		*"\"$1\""*) rest=${rest#*"\"$1\""} ;;
		*) return 0 ;;
		esac
		found=$(printf '%s\n' "$rest" | sed -n -E \
			-e "s/^[[:space:]]*:[[:space:]]*$2.*/=\\1/p" -e t -e 's/^[[:space:]]*:.*/:/p')
		case $found in
		=*)
			printf '%s' "${found#=}"
			return 0
			;;
		:) return 0 ;;
		esac
	done
}

# A JSON string's contents, with the escapes a path or a name carries undone.
STRING='"(([^"\\]|\\.)*)"'

text() {
	found=$(value "$1" "$STRING")
	case $found in
	*\\*) found=$(printf '%s\n' "$found" | sed 's|\\\([\\"/]\)|\1|g') ;;
	esac
	printf '%s' "$found"
}

# Leading zeros off, so `$(( ))` does not read the digits as octal.
unpadded() {
	set -- "$1"
	while :; do
		case $1 in
		0?*) set -- "${1#0}" ;;
		*) break ;;
		esac
	done
	printf '%s' "${1:-0}"
}

# `remaining_percentage` rounded half to even, as wcp's Python `round` does,
# by moving the decimal point rather than by floating point: `printf %.0f`
# rounds a long double in bash and a double in dash. Up to 15 digits of
# mantissa, where rounding the decimal and rounding the double Python parses it
# into agree, and up to 15 digits before the point. Anything else — a null, a
# string, a longer number — costs the segment.
rounded() {
	number=$(value remaining_percentage \
		'(-?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?)([^0-9.eE+-]|$)')
	[ -n "$number" ] || return 0
	sign=
	case $number in -*) sign=- number=${number#-} ;; esac
	exponent=0
	case $number in *[eE]*) exponent=${number#*[eE]} number=${number%%[eE]*} ;; esac
	exponent=${exponent#+}
	scale=+
	case $exponent in -*) scale=- exponent=${exponent#-} ;; esac
	exponent=$(unpadded "$exponent")
	whole=${number%%.*}
	fraction=
	case $number in *.*) fraction=${number#*.} ;; esac
	digits=$whole$fraction
	[ "${#digits}" -le 15 ] || return 0
	if [ "${#exponent}" -gt 4 ]; then
		# Out past any double: Python reads infinity, or zero.
		[ "$scale" = - ] || return 0
		exponent=9999
	fi
	point=$((${#whole} $scale exponent))
	[ "$point" -le 15 ] || return 0
	if [ "$point" -lt 0 ]; then
		whole=0 fraction=0
	else
		whole=0 fraction=$digits
		while [ "$point" -gt 0 ]; do
			next=${fraction%"${fraction#?}"}
			whole=$whole${next:-0}
			fraction=${fraction#?}
			point=$((point - 1))
		done
	fi
	whole=$(unpadded "$whole")
	first=${fraction%"${fraction#?}"}
	up=
	case $first in
	[6-9]) up=1 ;;
	5)
		case ${fraction#?} in
		*[1-9]*) up=1 ;;
		*) case $whole in *[13579]) up=1 ;; esac ;;
		esac
		;;
	esac
	[ -n "$up" ] && whole=$((whole + 1))
	[ "$whole" -eq 0 ] && sign=
	printf '%s%s' "$sign" "$whole"
}

line=
segment() {
	line="$line${line:+$SEPARATOR}$DIM$1$RESET$3$2$RESET"
}

cwd=$(text cwd)
[ -n "$cwd" ] || cwd=$(pwd -P 2>/dev/null)
segment "dir:" "$cwd" "$BLUE"

session=$(text session_name)
[ -n "$session" ] && segment "session:" "$session" "$CYAN"

remaining=$(rounded)
if [ -n "$remaining" ]; then
	if [ "$remaining" -le "$CONTEXT_ALERT" ]; then
		colour=$RED
	elif [ "$remaining" -le "$CONTEXT_WARN" ]; then
		colour=$YELLOW
	else
		colour=$GREEN
	fi
	segment "ctx:" "$remaining%" "$colour"
fi

printf '%s' "$line"
