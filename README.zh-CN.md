# SynoRing SDK

SynoRing 开发者戒指的 SDK。戒指通过 BLE 输出六轴 IMU、戒指端解算的姿态和电容触摸条数据。

[English](README.md)

| | 路径 | 状态 |
| --- | --- | --- |
| 通信协议 | [`proto/`](proto/PROTOCOL.md) | 0.1.1 |
| Python（`synosdk`） | [`python/`](python/README.md) | 预览版，支持 macOS、Windows、Linux |
| C++17（`synosdk`） | [`cpp/`](cpp/README.md) | 预览版，支持 Linux（BlueZ）；其他平台可接入自己的传输层 |
| TypeScript（`@synolabs/ringsdk`） | [`typescript/`](typescript/README.md) | 预览版，支持浏览器和 Electron（Web Bluetooth）；其他平台可接入自己的传输层 |
| 解码测试向量 | [`conformance/`](conformance/README.md) | 所有 SDK 共用 |

戒指固件同样开源：[SynoRing/ring-firmware](https://github.com/SynoRing/ring-firmware)。

> **预览版说明。** 各 SDK 的离线测试全部通过，对共用测试向量的解码结果逐字节一致；但当前版本还没有在真实戒指上运行过，C++ 的 Linux 后端也还没有实际编译过。Python 和 C++ 目录下的 README 列出了已验证和未验证的具体内容。

## Python

```
pip install synosdk
```

```python
import synosdk

with synosdk.Ring.connect() as ring:                 # 连接范围内的第一枚戒指
    print(ring.info.serial, ring.status().battery)
    with ring.stream_imu(profile="realtime", orientation=True) as imu:
        imu.zero()                                    # 以当前姿态为参考
        for sample in imu:
            print(sample.accel_g, sample.gyro_dps, sample.orientation)
```

另有同名的 asyncio 接口（`from synosdk import aio`）、录制与回放、让多个程序共用一枚戒指的 WebSocket Hub、固件升级，以及 `synosdk` 命令行工具。详见 [`python/README.md`](python/README.md) 和 [`examples/python`](examples/python)。

## C++

```sh
cmake -S cpp -B cpp/build -G Ninja
cmake --build cpp/build
```

```cpp
#include <synosdk/synosdk.hpp>

int main() {
    synosdk::Ring ring = synosdk::Ring::connect();   // 连接范围内的第一枚戒指

    synosdk::StreamOptions options;
    options.profile = synosdk::Profile::Realtime;
    options.orientation = ring.info().capabilities.orientation;
    synosdk::ImuStream imu = ring.stream_imu(options);

    if (auto sample = imu.latest()) {
        // sample->accel_g, sample->gyro_dps, sample->orientation
    }
}
```

原生 C++17 实现，除标准库外没有其他依赖（Linux BLE 后端需要 libsystemd）。详见 [`cpp/README.md`](cpp/README.md) 和 [`examples/cpp`](examples/cpp)。

## 戒指提供的数据

- 加速度计和陀螺仪，采样率 30 到 960 Hz，带设备时钟时间戳，SDK 负责换算到主机时间。
- 每个样本附带一个姿态四元数，由 IMU 芯片内的融合算法给出，最高 480 Hz。没有磁力计，航向是相对值，会缓慢漂移。
- Qvar（电荷变化检测）通道，单位毫伏，采样率不超过 240 Hz 时每个样本附带一个值；仅限带有 Qvar 电极的戒指。
- 触摸位置和各电极的数值；可以调节触摸阈值和每个电极的增益，也可以重新校准空闲基线。
- 低延迟和不丢数据两种传输预设。

SDK 按服务 UUID 发现戒指，不依赖广播名，也不需要配对。在实验室以外使用开发者戒指前，请先阅读[安全说明](proto/PROTOCOL.md#security)：链路没有加密，固件升级没有鉴权。

## 协议

[`proto/synoring.proto`](proto/synoring.proto) 是固件和所有 SDK 的唯一协议定义；[`proto/PROTOCOL.md`](proto/PROTOCOL.md) 说明 GATT 布局、握手流程、单位、时间基准和兼容规则。SDK 连接时会检查协议版本，不匹配时会指出该升级哪一侧。

## 目录结构

```
proto/         协议定义与说明
python/        Python 包
cpp/           C++ 库
typescript/    TypeScript 包
examples/      各语言的示例程序
conformance/   所有 SDK 都必须复现的解码测试向量
```

## 许可证

Apache-2.0，见 [LICENSE](LICENSE)。C++ 库内含 [nanopb](https://github.com/nanopb/nanopb)（zlib 许可证），位于 `cpp/third_party/nanopb`。
