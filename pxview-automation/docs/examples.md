# Python 自动化示例

## 查询设备和工具

```python
from pxview_automation import McpClient

with McpClient() as client:
    client.connect()
    print(client.get_devices(include_simulation_devices=True))
    print(client.tool_names)
    client.dump_schema("mcp-schema.json")
```

## Demo 采集与 CSV 导出

以下脚本使用模拟设备，不需要连接真实硬件。采集、读取和导出使用同一个活动会话。

```python
from pathlib import Path
from pxview_automation import McpClient

with McpClient() as client:
    client.connect()
    demo = client.get_demo_device()
    client.create_session(device_id=demo["id"])
    client.switch_work_mode(0)

    client.start_capture(
        digitalChannels=[0, 1],
        digitalSampleRate=1_000_000,
        channelMode="Buffer",
        captureMode="single",
        durationSeconds=0.1,
    )
    client.wait_capture(timeout_seconds=30)
    print(client.get_capture_status())
    print(client.get_samples_meta(0, "logic", 0, 1000))

    output = Path("output").resolve()
    output.mkdir(exist_ok=True)
    client.export_raw_data("csv", str(output), digital_channels=[0, 1])
```

输出目录由运行 PXView 服务的计算机解释。远程服务需要使用该计算机上的路径。

## 高层采集接口

```python
from pxview_automation import PXView

with PXView() as pxv:
    pxv.connect()
    demo = pxv.get_demo_device()
    status = pxv.capture(
        demo["id"],
        channels=[0, 1],
        sample_rate=1_000_000,
        duration_s=0.1,
    )
    print(status)
    print(pxv.get_logic_samples_meta(0, start=0, count=1000))
```

## I2C 解码

先查询可用解码器及其通道定义。以下使用 i2c_c 作为示例，通道映射需符合实际信号。

```python
from pxview_automation import McpClient

with McpClient() as client:
    client.connect()
    demo = client.get_demo_device()
    client.create_session(device_id=demo["id"])
    client.switch_work_mode(0)
    print(client.list_analyzers())
    print(client.get_analyzer_options("i2c_c"))
    analyzer = client.add_analyzer(
        "i2c_c",
        settings={"channelMap": {"scl": 0, "sda": 1}},
    )
    analyzer_id = analyzer["analyzerId"] if isinstance(analyzer, dict) else analyzer
    client.start_capture(
        digitalChannels=[0, 1],
        digitalSampleRate=1_000_000,
        channelMode="Buffer",
        captureMode="single",
        durationSeconds=0.1,
        pattern="i2c",
    )
    client.wait_capture(timeout_seconds=30)
    print(client.get_analyzer_results(analyzer_id))
```

解码结果取决于采集到的信号以及解码任务是否完成。实际设备不使用 Demo pattern 参数。

## 保存与读取采集文件

在已经采集完成的活动会话中执行：

```python
client.save_capture("C:/captures/test.pxc")
client.load_capture("C:/captures/test.pxc")
```

## 异常处理

```python
from pxview_automation import McpClient, PxvError

try:
    with McpClient() as client:
        client.connect()
        print(client.get_devices())
except PxvError as exc:
    print(f"PXView error: {exc}")
```

## 管理后台进程

```python
from pxview_automation import PXViewProcess, McpClient

with PXViewProcess(exe_path="C:/PXView/PXView.exe") as proc:
    with McpClient(url=f"http://127.0.0.1:{proc.port}/mcp") as client:
        client.connect()
        print(client.get_devices(include_simulation_devices=True))
```
