# LibreOffice

The module installs The Document Foundation's LibreOffice 26.8.3 for Linux amd64 and its Russian language pack. It unpacks the vendor's Debian packages with their notices and runs the binaries through nix-ld. [LibreOffice downloads](https://www.libreoffice.org/download/?type=deb-x86_64)

## Use

Open LibreOffice, Writer, Calc, Impress, Draw, Math or Base from Office, double-click a document in the file manager, or run `libreoffice [FILE ...]`. The six programs' entries are the vendor's, which name every type each one opens, Microsoft's Word, Excel and PowerPoint documents among them. The base release has English menus. The installed Russian pack can be selected in Tools, Options, Languages and Locales, General. Restart LibreOffice after a change. The vendor does not offer a Kyrgyz interface pack for this release.

## Results

On the Linux reference, the Writer document, the Calc sheet and the Impress slide reopened in the Russian interface. Calc kept the formula and its recalculated value of 48. Firefox displayed the exported Writer text on one page, and pdftotext recovered it.

## Tests

With Python 3 and `pdftotext` available, run `sh nix/apps/libreoffice/prove.sh` from the desktop. Make and reopen a Writer document, a Calc sheet whose formula recalculates, and an Impress presentation. Check the layout of the exported PDF in a viewer. The script checks the saved text, the stored formula and its value, the slide title and the exported text.
