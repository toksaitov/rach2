# Python and pip

Import this directory as a NixOS module to install one Python with `pip`, `pip3` and `python3 -m pip`. The interpreter and the system packages belong to the current generation. A virtual environment belongs to the user who creates it.

## Use

```sh
python3 -m venv myproject/.venv
myproject/.venv/bin/python -m pip install ./example-1.0-py3-none-any.whl
myproject/.venv/bin/python -m pip install idna
```

A pure Python wheel needs no compiler. A source distribution or a native wheel may need a toolchain or shared libraries. The system interpreter's package set changes through Nix.

## Tests

Run `sh nix/python/prove.sh` as an ordinary user. It compares the three pip commands, makes a local wheel, installs it and a wheel from the configured index, imports both, upgrades and removes packages, recreates the environment and checks the system interpreter for the local module. It needs an index with idna 3.10 and 3.11.

In the Linux reference, all three commands used Python 3.14.10 and pip 26.2.2. The desktop account installed the local wheel and idna from the index, upgraded and removed them, and installed the local wheel again in the recreated environment.

On Rach2 in QEMU, the script passed as the desktop account with pip 26.2.2 and Python 3.14, idna coming from PyPI.

On the Lenovo, on 2026-12-17, the script passed as the desktop account.
