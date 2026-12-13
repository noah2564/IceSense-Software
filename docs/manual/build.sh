#!/usr/bin/env bash
# Prints the one-page manuals to PDF with headless Chrome (macOS path; set CHROME to override).
# Usage: docs/manual/build.sh   -> technician.pdf, lab.pdf next to their .html sources.
set -euo pipefail
cd "$(dirname "$0")"
CHROME="${CHROME:-/Applications/Google Chrome.app/Contents/MacOS/Google Chrome}"
for f in technician lab; do
  [ -f "$f.html" ] || continue
  "$CHROME" --headless=new --disable-gpu --no-pdf-header-footer --print-to-pdf="$PWD/$f.pdf" "file://$PWD/$f.html" 2>/dev/null
  echo "$f.pdf"
done
