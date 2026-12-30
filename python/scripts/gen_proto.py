"""Regenerate the checked-in protobuf bindings in src/synosdk/_proto.

Sources: ../proto/synoring.proto (the wire protocol, shared by every SDK and
the firmware) and python/proto/synosdk_record.proto (the recording container).

    python scripts/gen_proto.py [--check]

Needs grpcio-tools (``pip install synosdk[dev]``). Generate with the oldest
protoc you can: gencode loads on newer protobuf runtimes, not on older ones.
``--check`` only verifies that the checked-in files match the schema.
"""

import argparse
import hashlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

PYTHON = Path(__file__).resolve().parents[1]
WIRE_DIR = PYTHON.parent / "proto"
RECORD_DIR = PYTHON / "proto"
DEST = PYTHON / "src" / "synosdk" / "_proto"
INIT = '"""Generated protobuf bindings. Do not edit; run scripts/gen_proto.py."""\n'


def generate(dest):
    """Write every generated file into ``dest`` and return their names."""
    schema = (WIRE_DIR / "synoring.proto").read_bytes()
    subprocess.run(
        [
            sys.executable,
            "-m",
            "grpc_tools.protoc",
            f"-I{WIRE_DIR}",
            f"-I{RECORD_DIR}",
            f"--python_out={dest}",
            str(WIRE_DIR / "synoring.proto"),
            str(RECORD_DIR / "synosdk_record.proto"),
        ],
        check=True,
    )
    record = dest / "synosdk_record_pb2.py"
    text = record.read_text(encoding="utf8")
    patched = text.replace("import synoring_pb2 as", "from . import synoring_pb2 as")
    if patched == text:
        raise SystemExit("protoc output changed: could not make the import relative")
    record.write_text(patched, encoding="utf8")
    version = int(re.search(rb"\bPROTO_VERSION\s*=\s*(\d+)", schema)[1])
    (dest / "_meta.py").write_text(
        '"""Schema provenance. Do not edit; run scripts/gen_proto.py."""\n\n'
        f"PROTO_VERSION = {version}\n"
        f'SCHEMA_SHA256 = "{hashlib.sha256(schema).hexdigest()}"\n',
        encoding="utf8",
    )
    (dest / "__init__.py").write_text(INIT, encoding="utf8")
    return ["__init__.py", "_meta.py", "synoring_pb2.py", "synosdk_record_pb2.py"]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true", help="fail if the bindings are stale")
    args = parser.parse_args()
    if not args.check:
        DEST.mkdir(parents=True, exist_ok=True)
        generate(DEST)
        print(f"Generated {DEST}")
        return
    with tempfile.TemporaryDirectory() as tmp:
        stale = [
            name
            for name in generate(Path(tmp))
            if not (DEST / name).exists()
            or (DEST / name).read_bytes() != (Path(tmp) / name).read_bytes()
        ]
    if stale:
        raise SystemExit(f"Stale generated files: {', '.join(stale)}; run scripts/gen_proto.py")
    print("Generated bindings are up to date")


if __name__ == "__main__":
    main()
