"""Packaging invariants: optional dependencies, generated code, CLI, NumPy helpers."""

import hashlib
import importlib.util
import json
import os
import subprocess
import sys
from pathlib import Path

import pytest
from fakes import SERIAL, FakeTransport

import synosdk
from synosdk import cli
from synosdk._proto import _meta
from synosdk._proto import synoring_pb2 as pb
from synosdk._proto import synosdk_record_pb2 as record_pb
from synosdk.aio import Ring
from synosdk.recording.binary import BinaryWriter
from synosdk.recording.reader import is_jsonl, read_rows

PYTHON = Path(__file__).resolve().parents[1]
SRC = PYTHON / "src"


def test_importing_synosdk_pulls_in_no_optional_or_ble_dependency():
    code = (
        "import sys, synosdk, synosdk.aio, synosdk.cli, synosdk.diagnostics, synosdk.hub, "
        "synosdk.transport.hub, synosdk.tools.dump, synosdk.arrays\n"
        "loaded = [m for m in ('websockets', 'smpclient', 'numpy', 'bleak') if m in sys.modules]\n"
        "assert not loaded, loaded\n"
        "print(synosdk.__version__)\n"
    )
    result = subprocess.run(
        [sys.executable, "-c", code],
        capture_output=True,
        text=True,
        env={**os.environ, "PYTHONPATH": str(SRC)},
    )
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == synosdk.__version__ == "0.1.0a0"


def test_generated_bindings_match_the_shared_schema():
    schema = PYTHON.parent / "proto" / "synoring.proto"
    if not schema.exists():
        pytest.skip("not running from a repository checkout")
    assert hashlib.sha256(schema.read_bytes()).hexdigest() == _meta.SCHEMA_SHA256, (
        "proto/synoring.proto changed: run python/scripts/gen_proto.py"
    )
    assert pb.DESCRIPTOR.package == "synoring"
    assert record_pb.DESCRIPTOR.package == "synosdk"
    assert pb.PROTO_VERSION == _meta.PROTO_VERSION == 101
    assert pb.ImuBatch.DESCRIPTOR.fields_by_name["orientation"].number == 9
    assert pb.Capabilities.DESCRIPTOR.fields_by_name["orientation_max_hz"].number == 11
    assert pb.Capabilities.DESCRIPTOR.fields_by_name["qvar"].number == 12
    assert pb.ImuSample.DESCRIPTOR.fields_by_name["qvar"].number == 7
    assert pb.Command.DESCRIPTOR.fields_by_name["recalibrate_touch"].number == 12
    touch = pb.TouchConfig.DESCRIPTOR.fields_by_name
    assert touch["electrode_sensitivity_offset"].number == 6
    assert touch["electrode_gain_pct"].number == 7


def test_pyproject_declares_the_agreed_metadata():
    tomllib = pytest.importorskip("tomllib")
    project = tomllib.loads((PYTHON / "pyproject.toml").read_text())["project"]
    assert project["name"] == "synosdk" and project["version"] == synosdk.__version__
    assert project["license"] == "Apache-2.0"
    assert project["requires-python"] == ">=3.10"
    assert project["dependencies"] == ["bleak>=0.22", "protobuf>=5.26"]
    extras = project["optional-dependencies"]
    assert extras["ota"] == ["smpclient>=7.3"] and extras["hub"] == ["websockets>=14"]
    assert {"numpy", "dev"} <= set(extras)
    assert project["scripts"] == {"synosdk": "synosdk.cli:main"}


async def test_ota_without_smpclient_fails_with_install_hint():
    if importlib.util.find_spec("smpclient"):
        pytest.skip("smpclient is installed")
    async with Ring.connect(transport=FakeTransport(), reconnect=None) as ring:
        with pytest.raises(synosdk.OtaError, match=r"synosdk\[ota\]"):
            await ring.ota.images()


async def test_ota_needs_a_direct_ble_connection():
    pytest.importorskip("smpclient", reason="OTA needs the 'ota' extra (smpclient)")
    async with Ring.connect(transport=FakeTransport(), reconnect=None) as ring:
        with pytest.raises(synosdk.OtaError, match="direct BLE"):
            await ring.ota.images()


def test_cli_parser_has_no_name_selector(capsys):
    parser = cli.build_parser()
    args = parser.parse_args(["listen", "--serial", "ABC", "--orientation", "--duration", "1"])
    assert args.serial == "ABC" and args.orientation and args.profile == "realtime"
    assert parser.parse_args(["record", "out.bin"]).profile == "record"
    assert parser.parse_args(["scan"]).timeout == 5
    with pytest.raises(SystemExit):
        parser.parse_args(["info", "--name", "SynoRing_0001"])
    with pytest.raises(SystemExit):
        parser.parse_args(["--version"])
    assert capsys.readouterr().out.strip() == "synosdk 0.1.0a0 (protocol 0.1.1)"
    dump = parser.parse_args(["dump", "--gyro-fs", "250"])
    assert (dump.accel_fs, dump.gyro_fs) == (4, 250) and not hasattr(dump, "serial")


def test_cli_info_shows_the_dotted_protocol_version(monkeypatch, capsys):
    selectors = {}

    class Connector:
        @staticmethod
        def connect(**kwargs):
            selectors.update(kwargs)
            return Ring.connect(transport=FakeTransport(), reconnect=None)

    monkeypatch.setattr(cli, "Ring", Connector)
    assert cli.main(["info", "--serial", SERIAL]) == 0
    shown = json.loads(capsys.readouterr().out)
    assert shown["info"]["proto_version"] == 101 and shown["info"]["protocol"] == "0.1.1"
    assert shown["info"]["serial"] == SERIAL and "battery" in shown["status"]
    assert selectors["serial"] == SERIAL and selectors["address"] is None


def test_cli_reports_a_protocol_mismatch_with_dotted_versions(monkeypatch, capsys):
    class Connector:
        @staticmethod
        def connect(**kwargs):
            transport = FakeTransport()
            transport.protocol = 3
            return Ring.connect(transport=transport, reconnect=None)

    monkeypatch.setattr(cli, "Ring", Connector)
    with pytest.raises(SystemExit) as stopped:
        cli.main(["info"])
    assert stopped.value.code == 2
    assert capsys.readouterr().err == (
        "synosdk: Protocol mismatch: ring speaks protocol 0.0.3, "
        "this SDK supports 0.1.x: update the firmware.\n"
    )


def test_cli_replay_prints_json_rows(tmp_path, capsys):
    path = tmp_path / "session.bin"
    writer = BinaryWriter(path, {"t0_host": 1.0, "fmt": "bin"})
    writer.packet(
        "imu",
        pb.ImuBatch(odr_hz=240, t_dev_us=10, samples=[pb.ImuSample(az=8197)]).SerializeToString(),
        2.0,
    )
    writer.close()
    cli.main(["replay", str(path)])
    lines = capsys.readouterr().out.splitlines()
    assert lines[0].startswith('{"hdr"')
    assert '"ch": "imu"' in lines[1] and '"orientation": null' in lines[1]
    assert '"qvar_mv": null' in lines[1]


def test_binary_recording_is_never_mistaken_for_jsonl(tmp_path):
    # The first byte of a binary file is the low byte of the header length;
    # pad the header until that byte is "{" (0x7b).
    for pad in range(300):
        path = tmp_path / f"header-{pad}.bin"
        BinaryWriter(path, {"t0_host": 1.0, "pad": "x" * pad}).close()
        if path.read_bytes()[0] == 0x7B:
            break
    else:
        pytest.fail("could not build a header whose length starts with 0x7b")
    assert not is_jsonl(path)
    assert list(read_rows(path)) == [{"hdr": {"t0_host": 1.0, "pad": "x" * pad}}]
    text = tmp_path / "session.jsonl"
    text.write_text('{"hdr": {"t0_host": 1.0}}\n')
    assert is_jsonl(text)


def test_numpy_arrays_from_samples_and_recordings(tmp_path):
    np = pytest.importorskip("numpy", reason="needs the 'numpy' extra")
    from synosdk import arrays, codec
    from synosdk.clock import DeviceClock
    from synosdk.types import ImuConfig

    plain = pb.ImuBatch(
        odr_hz=240, t_dev_us=1000, samples=[pb.ImuSample(ax=8197, gz=100, qvar=156)]
    )
    oriented = pb.ImuBatch(
        odr_hz=240,
        t_dev_us=9000,
        seq=1,
        samples=[pb.ImuSample(), pb.ImuSample(ay=1)],
        orientation=bytes(12),
    )
    clock = DeviceClock()
    batches = [
        codec.imu(b.SerializeToString(), ImuConfig(), clock, 1.0, qvar=b is plain)
        for b in (plain, oriented)
    ]
    data = arrays.imu_arrays([batches[0], *batches[1].samples])
    assert data["t_dev_us"].tolist() == [1000, 9000, 13167]
    assert data["accel_g"].shape == (3, 3) and data["gyro_dps"][0, 2] == pytest.approx(7)
    assert np.isnan(data["orientation"][0]).all()
    assert data["orientation"][1].tolist() == [1, 0, 0, 0]
    assert data["qvar_mv"][0] == pytest.approx(2) and np.isnan(data["qvar_mv"][1:]).all()
    empty = arrays.imu_arrays([])
    assert empty["accel_g"].shape == (0, 3) and empty["orientation"].shape == (0, 4)
    assert empty["qvar_mv"].shape == (0,)
    path = tmp_path / "arrays.bin"
    writer = BinaryWriter(path, {"t0_host": 1.0})
    writer.packet("imu", oriented.SerializeToString(), 2.0)
    writer.close()
    loaded = arrays.load_imu(path)
    assert loaded["t_dev_us"].tolist() == [9000, 13167]
    assert loaded["orientation"].tolist() == [[1, 0, 0, 0], [1, 0, 0, 0]]
    assert np.isnan(loaded["qvar_mv"]).all()  # the recording's header names no Qvar electrode
