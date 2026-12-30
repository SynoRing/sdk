# Conformance vectors

Every SDK in this repository must decode the same bytes to the same values.
The files here pin that down.

## `decode/`

Each SDK ships a small dump tool that reads notification payloads and prints
one JSON line per IMU sample or touch frame:

| SDK | Tool |
| --- | --- |
| Python | `synosdk dump --accel-fs 4 --gyro-fs 2000` |
| C++ | `synosdk_dump --accel-fs 4 --gyro-fs 2000` |
| TypeScript | `synosdk-dump --accel-fs 4 --gyro-fs 2000` |

Input, on stdin: one payload per line as `<channel> <hex>`, where the channel
is `imu` or `touch`. Blank lines and lines starting with `#` are ignored.

Output, on stdout:

```
{"ch":"imu","seq":9,"i":0,"t_dev_us":1000,"a":[1.000034,-0.000122,0.000000],"g":[0.000000,0.000000,7.000000],"q":[0.000000,0.000000,0.000000,1.000000],"qvar_mv":0.500000}
{"ch":"touch","t_dev_us":77,"active":true,"position":0.250000,"sensors":[1,-2,3]}
```

`q` is `[w,x,y,z]` or `null`; `qvar_mv` is `ImuSample.qvar / 78` and is
printed for every sample, since the tool has no capabilities to consult;
floats have six decimals; there are no spaces. The conversion rules are those
of [`proto/PROTOCOL.md`](../proto/PROTOCOL.md).

| Input | Expected output | Contents |
| --- | --- | --- |
| `edge.txt` | `edge.expected.jsonl` | Hand-written edge cases: rounding ties, missing rates, orientation length mismatches, extreme timestamps, Qvar |
| `generated.txt` | `generated.expected.jsonl` | 321 payloads from `make_generated.py`, which uses the official protobuf runtime and the rules alone, not any SDK |

Both SDK test suites run their tool over both inputs and compare the output
byte for byte. A new SDK passes when it does the same.

To regenerate `generated.*` (the output is deterministic):

```sh
protoc -I proto --descriptor_set_out=/tmp/synoring.desc proto/synoring.proto
python3 conformance/decode/make_generated.py /tmp/synoring.desc
```
