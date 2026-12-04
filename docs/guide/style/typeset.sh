#!/bin/sh
# typeset.sh: Markdown -> pandoc -> XeLaTeX. A typesetter, not a browser printing a web page.
#
# usage: sh typeset.sh OUT.pdf COVER.tex|- IN1.md [IN2.md ...]
#   OUT.pdf     where the PDF goes (its folder must already exist); OUT.log lands beside it
#   COVER.tex   a title page included before the body (pandoc -B); pass "-" for none
#   IN*.md      the Markdown parts in reading order; images resolve relative to each part's folder
# env:
#   STYLE         folder holding template.tex and header.tex (default: this script's folder)
#   PANDOC_EXTRA  extra pandoc flags, e.g. "-f markdown-tex_math_dollars" for documents full of dollar amounts
#   NUMBERING     "no" to drop --number-sections when the headings already carry their own numbers
#   TOC_DEPTH     heading levels listed on the contents page (default 2)
#
# Runs on Linux or inside WSL. Needs: pandoc 3.x, xelatex (TeX Live 2023+), the Liberation fonts,
# poppler-utils (pdfinfo, pdffonts).
#
# This copy belongs to the Headroom guide (docs/guide/build.py runs it, from docs/guide). It differs
# from the general-purpose original in three places: a Lua filter, STYLE/boxes.lua, runs
# when it exists (callout boxes, wrapped code, included listings, bold table headers); TOC_DEPTH is
# read; and the glyph and overfull counts are taken from XeLaTeX's last run only.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
STYLE=${STYLE:-$HERE}
OUT=$1
COVER=$2
if [ -z "$OUT" ] || [ -z "$COVER" ] || [ -z "$3" ]; then
  echo "usage: sh typeset.sh OUT.pdf COVER.tex|- IN1.md [IN2.md ...]" >&2
  exit 2
fi
shift 2

# Let pandoc find images next to each Markdown part, wherever this script is run from.
RP=.
for f in "$@"; do
  RP="$RP:$(cd "$(dirname "$f")" && pwd)"
done

if [ "$COVER" != "-" ]; then
  set -- "$@" -B "$COVER"
fi

# NUMBERING=no drops --number-sections (then headings carry their own numbers, or none).
if [ "${NUMBERING:-yes}" != "no" ]; then
  set -- "$@" --number-sections
fi

# The book's Lua filter, when the style folder has one.
if [ -f "$STYLE/boxes.lua" ]; then
  set -- "$@" --lua-filter="$STYLE/boxes.lua"
fi

LOG=${OUT%.pdf}.log

# shellcheck disable=SC2086  # PANDOC_EXTRA is meant to word-split
pandoc "$@" -o "$OUT" --verbose \
  --pdf-engine=xelatex --template="$STYLE/template.tex" -H "$STYLE/header.tex" \
  --resource-path="$RP" \
  --toc --toc-depth="${TOC_DEPTH:-2}" --highlight-style=kate \
  -V documentclass=article -V fontsize=10.5pt \
  -V mainfont="Liberation Serif" -V sansfont="Liberation Sans" -V monofont="Liberation Mono" \
  -V toc-title="Contents" -V linkcolor=black -V colorlinks=true \
  $PANDOC_EXTRA > "$LOG" 2>&1 || {
    echo "pandoc failed; last 40 lines of $LOG:" >&2
    tail -40 "$LOG" >&2
    exit 1
  }

echo "== $OUT"
pdfinfo "$OUT" | grep -E '^(Pages|Producer|Page size)'
# pandoc runs XeLaTeX two or three times; only the last run describes the PDF.
LAST=$(awk '/^\[makePDF\] Run #/ {n = NR} END {print n + 0}' "$LOG")
missing=$(tail -n +"$LAST" "$LOG" | grep -c 'Missing character' || true)
overfull=$(tail -n +"$LAST" "$LOG" | grep -c 'Overfull' || true)
echo "missing glyphs: $missing   overfull boxes: $overfull   (last run; details: $LOG)"
printf 'fonts: '
pdffonts "$OUT" | awk 'NR>2 {print $1}' | sed 's/^[A-Z]*+//' | sort -u | tr '\n' ' '
echo
