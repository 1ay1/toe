#!/bin/sh
# SPDX-License-Identifier: LGPL-2.0-or-later
# Run esctest2 (the xterm maintainer's conformance suite) against toe.
#
#   tools/esctest.sh [include-regex] [extra esctest args...]
#
# Needs a toe_term binary (tools/toe_term.cpp) and an esctest2 checkout:
#   ESCTEST=/path/to/esctest2/esctest  TOE_TERM=/path/to/toe_term
# Prints the summary line; the full log is in $LOG (default /tmp/esctest.log).
set -eu
ESCTEST=${ESCTEST:-/tmp/esctest2/esctest}
TOE_TERM=${TOE_TERM:-/tmp/toe_term}
LOG=${LOG:-/tmp/esctest.log}
INC=${1:-.*}
[ $# -gt 0 ] && shift
cd "$ESCTEST"
# Targets CURRENT xterm (patch 400+): modern reverse-wrap, window ops enabled.
#
# Checksums: esctest (with --xterm-checksum=1) decodes DECRQCRA as the
# negated per-cell sum WITHOUT video attributes, i.e. xterm with
# checksumExtension bit 1. toe defaults to DEC's VT520 algorithm (attributes
# included), so the run first selects that variant with XTCHECKSUM (CSI 2 # y),
# exactly as one would configure xterm. esctest's per-test reset doesn't undo it.
RUN=$(mktemp)
cat > "$RUN" <<'EOF'
#!/bin/sh
printf '\033[2#y'
exec python3 esctest.py "$@"
EOF
chmod +x "$RUN"
# esctest assumes stock xterm's colours (black on white): OSC 110 restores
# "the default foreground", which it expects to be black.
TOE_TERM_XTERM_COLORS=1 timeout 600 "$TOE_TERM" -s 80x25 -- "$RUN" \
    --expected-terminal=xterm --xterm-version=400 --xterm-reverse-wrap=400 \
    --xterm-checksum=1 --max-vt-level=5 --options xtermWinopsEnabled \
    --timeout=0.3 --no-print-logs --logfile="$LOG" --include="$INC" "$@" >/dev/null 2>&1 || true
rm -f "$RUN"
grep -E "tests passed" "$LOG" | tail -1
