#!/bin/sh
# Install, upgrade and remove wheels as an ordinary user.
set -eu
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

[ "$(id -u)" -ne 0 ] || { echo "pip-proof: run as an ordinary user" >&2; exit 1; }
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-pip.XXXXXX")
export PIP_NO_CACHE_DIR=1 PIP_DISABLE_PIP_VERSION_CHECK=1
version=$(python3 -m pip --version)
[ "$(pip --version)" = "$version" ]
[ "$(pip3 --version)" = "$version" ]
printf '%s\n' "$version"

python3 - "$work" <<'PY'
import base64
import hashlib
from pathlib import Path
import sys
from zipfile import ZipFile

dist = "rach2_sample-1.0.dist-info"
files = {
    "rach2_sample.py": b"answer = 42\n",
    f"{dist}/METADATA": b"Metadata-Version: 2.1\nName: rach2-sample\nVersion: 1.0\n",
    f"{dist}/WHEEL": b"Wheel-Version: 1.0\nRoot-Is-Purelib: true\nTag: py3-none-any\n",
}
with ZipFile(Path(sys.argv[1]) / "rach2_sample-1.0-py3-none-any.whl", "w") as wheel:
    record = []
    for name, data in files.items():
        digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=")
        wheel.writestr(name, data)
        record.append(f"{name},sha256={digest.decode()},{len(data)}\n")
    wheel.writestr(f"{dist}/RECORD", "".join(record) + f"{dist}/RECORD,,\n")
PY

venv=$work/venv
python3 -m venv "$venv"
"$venv/bin/pip" install --no-index "$work/rach2_sample-1.0-py3-none-any.whl"
"$venv/bin/python" -c 'import rach2_sample; assert rach2_sample.answer == 42'
"$venv/bin/pip" install --only-binary=:all: idna==3.10
"$venv/bin/python" -c 'import idna; assert idna.__version__ == "3.10"'
"$venv/bin/pip" install --only-binary=:all: --upgrade idna==3.11
"$venv/bin/python" -c 'import idna; assert idna.__version__ == "3.11"'
"$venv/bin/pip" uninstall -y idna rach2-sample
"$venv/bin/python" -c 'from importlib.util import find_spec; assert not find_spec("idna") and not find_spec("rach2_sample")'
python3 -m venv --clear "$venv"
"$venv/bin/python" -m pip --version
"$venv/bin/pip" install --no-index "$work/rach2_sample-1.0-py3-none-any.whl"
"$venv/bin/python" -c 'import rach2_sample; assert rach2_sample.answer == 42'
python3 -c 'from importlib.util import find_spec; assert not find_spec("rach2_sample")'
printf 'pip-proof: interpreter, file and index wheels, upgrade, removal and recreation passed\n'
