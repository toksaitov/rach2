"""Check the saved text, formula and slide from the LibreOffice proof."""

from pathlib import Path
import sys
from xml.etree import ElementTree
from zipfile import ZipFile


def content(directory, suffix):
    """Read a native document's content XML from its package."""
    with ZipFile(directory / ("proof." + suffix)) as document:
        return ElementTree.fromstring(document.read("content.xml"))


directory = Path(sys.argv[1])
for suffix, text in (("odt", "Rach2 writer proof"), ("odp", "Rach2 slide proof")):
    if text not in "".join(content(directory, suffix).itertext()):
        sys.exit("office-proof: %s text absent" % suffix)

table = "{urn:oasis:names:tc:opendocument:xmlns:table:1.0}"
office = "{urn:oasis:names:tc:opendocument:xmlns:office:1.0}"
for cell in content(directory, "ods").iter(table + "table-cell"):
    if cell.get(table + "formula") == "of:=[.A1]*[.B1]" and cell.get(office + "value") == "48":
        break
else:
    sys.exit("office-proof: expected product formula with a value of 48")
