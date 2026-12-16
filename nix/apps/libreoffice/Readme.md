# LibreOffice

The module installs The Document Foundation's LibreOffice 26.8.3 for Linux amd64 and its Russian language pack. It unpacks the vendor's Debian packages with their notices and runs the binaries through nix-ld. [LibreOffice downloads](https://www.libreoffice.org/download/?type=deb-x86_64)

## Use

Open LibreOffice, Writer, Calc, Impress, Draw, Math or Base from Office, double-click a document in the file manager, or run `libreoffice [FILE ...]`. The six programs' entries are the vendor's, which name every type each one opens, Microsoft's Word, Excel and PowerPoint documents among them. LibreOffice's menus follow the session: Russian in a Russian or a Kyrgyz session, since the vendor offers no Kyrgyz interface pack for this release, and English in any other. Tools, Options, Languages and Locales, General picks another for the account; restart LibreOffice after a change.

## Results

On the Linux reference, the Writer document, the Calc sheet and the Impress slide reopened in the Russian interface. Writer started from the menu of a Kyrgyz session opened in Russian, for an account that had opened it in English there before and for a new one, with Kyrgyz as the document's language, and in English in an English session. Calc kept the formula and its recalculated value of 48. Firefox displayed the exported Writer text on one page, and pdftotext recovered it.

On Rach2, on the installed system's desktop in QEMU, the script passed. Writer opened a blank document under its welcome window, Calc under its tip of the day and Impress under its choice of templates. The three documents reopened with their text, their formula and their slide, Firefox showed the exported page, and after Russian was chosen in the options the menus came back in Russian.

On the Lenovo, on 2026-12-17, the script passed. Writer's first window came 5 seconds after the click in the menu. The three documents reopened with their text, the formula's 48 and the slide, and Firefox showed the exported page.

## Tests

With Python 3 and `pdftotext` available, run `sh nix/apps/libreoffice/prove.sh` from the desktop. Make and reopen a Writer document, a Calc sheet whose formula recalculates, and an Impress presentation. Check the layout of the exported PDF in a viewer. The script checks the saved text, the stored formula and its value, the slide title and the exported text.
