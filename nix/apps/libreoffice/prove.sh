#!/bin/sh
# Make three native documents and validate the saved files and exported PDF.
set -eu
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-office.XXXXXX")
printf 'Save the four files in %s\n' "$work"
printf 'From Office, start Writer. Type Rach2 writer proof and save as proof.odt.\n'
printf 'Start Calc. Put 6 in A1, 7 in B1 and =A1*B1 in C1. Check 42.\n'
printf 'Change B1 to 8. Check 48 and save as proof.ods.\n'
printf 'Start Impress. Add a slide titled Rach2 slide proof and save as proof.odp.\n'
printf 'Close and reopen each document. Check the text, the formula and 48, and the slide.\n'
printf 'Export the Writer document as proof.pdf. Inspect its text and layout in a PDF viewer.\n'
printf 'Close the documents and type yes here.\n'
read -r answer
[ "$answer" = yes ]
python3 "$(dirname "$0")/check.py" "$work"
pdftotext "$work/proof.pdf" - | grep -Fx 'Rach2 writer proof'
printf 'office-proof: saved documents, recalculated cell and pdf text passed\n'
