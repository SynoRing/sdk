"""The frame-dump tool and the shared decode vectors (conformance/decode)."""

import io
import json
import os
import struct
import subprocess
import sys
from pathlib import Path

import pytest

from synosdk import cli, codec
from synosdk._proto import synoring_pb2 as pb
from synosdk.clock import DeviceClock
from synosdk.tools import dump
from synosdk.types import ImuConfig

DATA = Path(__file__).resolve().parents[2] / "conformance" / "decode"
VECTORS = [("edge", 43), ("generated", 1680)]
SRC = Path(__file__).resolve().parents[1] / "src"


def run(text, *args):
    out = io.StringIO()
    code = dump.main(list(args), stdin=io.StringIO(text), stdout=out)
    return code, out.getvalue().splitlines()


@pytest.mark.parametrize("name,count", VECTORS)
def test_vectors_match_the_expected_output(name, count):
    code, lines = run((DATA / f"{name}.txt").read_text(), "--accel-fs", "4", "--gyro-fs", "2000")
    assert code == 0
    assert lines == (DATA / f"{name}.expected.jsonl").read_text().splitlines()
    assert len(lines) == count


def test_command_line_reads_stdin_and_prints_json_lines():
    result = subprocess.run(
        [sys.executable, "-m", "synosdk.tools.dump", "--accel-fs", "4", "--gyro-fs", "2000"],
        input=(DATA / "edge.txt").read_text(),
        capture_output=True,
        text=True,
        env={**os.environ, "PYTHONPATH": str(SRC)},
        check=True,
    )
    assert result.stdout == (DATA / "edge.expected.jsonl").read_text()
    assert result.stderr == ""


def test_synosdk_dump_subcommand_is_the_same_tool(monkeypatch, capsys):
    monkeypatch.setattr(sys, "stdin", io.StringIO((DATA / "edge.txt").read_text()))
    assert cli.main(["dump", "--accel-fs", "4", "--gyro-fs", "2000"]) == 0
    printed = capsys.readouterr()
    assert printed.out == (DATA / "edge.expected.jsonl").read_text()
    assert printed.err == ""
    # Defaults are 4 g and 2000 dps; a bad line gives exit status 1 and is reported.
    monkeypatch.setattr(sys, "stdin", io.StringIO((DATA / "edge.txt").read_text() + "imu zz\n"))
    assert cli.main(["dump"]) == 1
    printed = capsys.readouterr()
    assert printed.out == (DATA / "edge.expected.jsonl").read_text()
    assert "payload is not an even number of hex digits" in printed.err


def test_synosdk_dump_runs_without_bleak():
    code = (
        "import sys, synosdk.cli\n"
        "status = synosdk.cli.main(['dump'])\n"
        "assert 'bleak' not in sys.modules\n"
        "sys.exit(status)\n"
    )
    result = subprocess.run(
        [sys.executable, "-c", code],
        input=(DATA / "edge.txt").read_text(),
        capture_output=True,
        text=True,
        env={**os.environ, "PYTHONPATH": str(SRC)},
    )
    assert result.returncode == 0, result.stderr
    assert result.stdout == (DATA / "edge.expected.jsonl").read_text()


def test_imu_line_format_key_order_and_six_decimals():
    batch = pb.ImuBatch(
        odr_hz=240,
        seq=9,
        t_dev_us=1000,
        samples=[pb.ImuSample(ax=8197, ay=-1, gz=100, qvar=-39)],
        orientation=struct.pack("<hhh", 0, 0, 32767),
    )
    code, lines = run(f"imu {batch.SerializeToString().hex()}\n")
    assert code == 0
    assert lines == [
        '{"ch":"imu","seq":9,"i":0,"t_dev_us":1000,'
        '"a":[1.000034,-0.000122,0.000000],"g":[0.000000,0.000000,7.000000],'
        '"q":[0.000000,0.000000,0.000000,1.000000],"qvar_mv":-0.500000}'
    ]
    row = json.loads(lines[0])
    assert list(row) == ["ch", "seq", "i", "t_dev_us", "a", "g", "q", "qvar_mv"]
    assert " " not in lines[0]


def test_touch_line_format():
    frame = pb.TouchFrame(t_dev_us=77, active=True, position=250, sensors=[1, -2, 3])
    released = pb.TouchFrame(t_dev_us=78, position=-1)
    text = f"touch {frame.SerializeToString().hex()}\ntouch {released.SerializeToString().hex()}\n"
    code, lines = run(text)
    assert code == 0
    assert lines == [
        '{"ch":"touch","t_dev_us":77,"active":true,"position":0.250000,"sensors":[1,-2,3]}',
        '{"ch":"touch","t_dev_us":78,"active":false,"position":null,"sensors":[]}',
    ]
    assert list(json.loads(lines[0])) == ["ch", "t_dev_us", "active", "position", "sensors"]


def test_full_scale_arguments_select_the_scale():
    batch = pb.ImuBatch(odr_hz=240, samples=[pb.ImuSample(ax=1000, gx=1000)])
    hexed = batch.SerializeToString().hex()
    _, default = run(f"imu {hexed}\n")
    _, wide = run(f"imu {hexed}\n", "--accel-fs", "16", "--gyro-fs", "250")
    assert json.loads(default[0])["a"][0] == 0.122 and json.loads(default[0])["g"][0] == 70.0
    assert json.loads(wide[0])["a"][0] == 0.488 and json.loads(wide[0])["g"][0] == 8.75
    with pytest.raises(SystemExit):
        run("", "--accel-fs", "3")


@pytest.mark.parametrize(
    "period,odr,expected",
    [
        (4150.5, 240, [0, 4150, 8301, 12452, 16602]),  # ties round half to even
        (0.5, 240, [0, 0, 1, 2, 2]),
        (0.0, 240, [0, 4167, 8333, 12500, 16667]),  # zero: 1e6 / odr_hz
        (0.0, 960, [0, 1042, 2083, 3125, 4167]),
        (1041.7, 0, [0, 1042, 2083, 3125, 4167]),  # the period wins over odr_hz
    ],
)
def test_per_sample_timestamps_follow_the_codec_rule(period, odr, expected):
    batch = pb.ImuBatch(
        odr_hz=odr,
        t_dev_us=5_000_000,
        sample_period_us=period,
        samples=[pb.ImuSample() for _ in expected],
    )
    _, lines = run(f"imu {batch.SerializeToString().hex()}\n")
    stamps = [json.loads(line)["t_dev_us"] - 5_000_000 for line in lines]
    assert stamps == expected
    # The tool and the SDK's stream decoder are one implementation.
    decoded = codec.imu(batch.SerializeToString(), ImuConfig(), DeviceClock(), 1.0)
    assert [s.t_dev_us - 5_000_000 for s in decoded.samples] == expected


def test_batch_without_any_rate_is_rejected(capsys):
    raw = pb.ImuBatch(seq=7, t_dev_us=7_000_000, samples=[pb.ImuSample(ax=7)]).SerializeToString()
    with pytest.raises(ValueError, match="neither sample_period_us nor odr_hz"):
        codec.imu(raw, ImuConfig(), DeviceClock(), 1.0)
    code, lines = run(f"imu {raw.hex()}\n")
    assert code == 1 and lines == []
    assert "line 1: ImuBatch carries neither" in capsys.readouterr().err


def test_comments_blank_lines_and_errors(capsys):
    code, lines = run("\n# comment\n   \n")
    assert code == 0 and lines == []
    for bad in ("imu\n", "imu zz\n", "imu 0\n", "audio 00\n", "imu 00 11\n", "imu ff\n"):
        code, lines = run(bad)
        assert code == 1 and lines == [], bad
    capsys.readouterr()
    # No hex is an empty payload: a valid, all-default TouchFrame.
    empty = '{"ch":"touch","t_dev_us":0,"active":false,"position":null,"sensors":[]}'
    assert run("touch\n") == (0, [empty]) and run("touch   \n") == (0, [empty])
    # A bad line is reported and skipped; the lines after it are still decoded.
    good = pb.TouchFrame(t_dev_us=5).SerializeToString().hex()
    code, lines = run(f"touch {good}\nimu zz\n\ntouch {good}\n")
    assert code == 1 and len(lines) == 2
    assert capsys.readouterr().err.startswith("line 2: ")
