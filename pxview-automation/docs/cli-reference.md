# CLI 完整命令参考

CLI 命令由 pxview-automation 提供。先启动 PXView 的 MCP 服务，再执行命令。全局选项必须位于子命令之前。

## 全局选项

| 选项 | 说明 |
|---|---|
| `-h, --help` | show this help message and exit |
| `--host` | MCP server host (default: 127.0.0.1) |
| `--port` | MCP server port (default: 10110) |
| `--timeout` | HTTP timeout in seconds |
| `--json` | Output raw JSON (for scripting) |
| `--auto-start` | Auto-start PXView --headless if server is not reachable |
| `--exe` | Path to PXView executable (for --auto-start) |

## 常用命令

先查询设备 ID，以下 1 仅为示例，请替换为列表返回的实际 ID。

```powershell
pxview-cli list-devices
pxview-cli capture --device 1 --channels 0,1 --rate 1M --time 1s
pxview-cli status
pxview-cli export --format csv --dir ./output --digital-channels 0,1
pxview-cli dump-schema --out mcp-schema.json
```

触发器请通过 MCP configure_trigger 预先配置；当前 CLI 的 --trigger 旧式参数会报出配置错误，不会静默生效。采集与导出命令应连接同一个运行中的服务。

## list-devices

```text
usage: pxview-cli list-devices [-h]
```

## scan

```text
usage: pxview-cli scan [-h]
```

## channels

```text
usage: pxview-cli channels [-h]
```

## capture

```text
usage: pxview-cli capture [-h] --device DEVICE [--channels CHANNELS]
                          [--analog-channels ANALOG_CHANNELS] [--rate RATE]
                          [--time TIME] [--samples SAMPLES]
                          [--threshold THRESHOLD] [--trigger TRIGGER]
                          [--no-wait]
```

| 参数 | 说明 |
|---|---|
| `--device` | Device ID (required) |
| `--channels` | Digital channels (e.g. 0,1,2-4) |
| `--analog-channels` | Analog channels |
| `--rate` | Sample rate in Hz (e.g. 1M, 100K) |
| `--time` | Capture duration (e.g. 1s, 500ms) |
| `--samples` | Sample count |
| `--threshold` | Threshold voltage |
| `--trigger` | Trigger spec: channel:type (e.g. 0:rising) |
| `--no-wait` | Don't wait for completion |

## decode

```text
usage: pxview-cli decode [-h] --protocol PROTOCOL [--device DEVICE]
                         [--channel-map CHANNEL_MAP] [--option OPTION]
```

| 参数 | 说明 |
|---|---|
| `--protocol` | Decoder name (e.g. i2c, spi, uart) (required) |
| `--device` | Device ID (for headless mode) |
| `--channel-map` | Channel mapping: name=index (e.g. --channel-map scl=0 --channel-map sda=1) |
| `--option` | Decoder option: key=value (e.g. --option baudrate=115200) |

## results

```text
usage: pxview-cli results [-h] --analyzer-id ANALYZER_ID [--max MAX]
```

| 参数 | 说明 |
|---|---|
| `--analyzer-id` | Analyzer instance ID (required) |
| `--max` | Max annotations |

## export

```text
usage: pxview-cli export [-h] [--format {csv,binary,vcd,hex,bits}] --dir DIR
                         [--digital-channels DIGITAL_CHANNELS]
                         [--analog-channels ANALOG_CHANNELS]
```

| 参数 | 说明 |
|---|---|
| `--format` |  |
| `--dir` | Output directory (required) |
| `--digital-channels` | Digital channels to export |
| `--analog-channels` | Analog channels to export |

## export-table

```text
usage: pxview-cli export-table [-h] [--analyzer-id ANALYZER_ID] --out OUT
```

| 参数 | 说明 |
|---|---|
| `--analyzer-id` | Specific analyzer (default: all) |
| `--out` | Output CSV file path (required) |

## samples

```text
usage: pxview-cli samples [-h] --channel CHANNEL [--start START]
                          [--count COUNT] [--type {logic,analog,dso}]
                          [--format {hex,bin,dec}]
```

| 参数 | 说明 |
|---|---|
| `--channel` | Channel index (required) |
| `--start` | Start sample index |
| `--count` | Number of samples |
| `--type` | Sample type |
| `--format` | Output format |

## status

```text
usage: pxview-cli status [-h]
```

## save

```text
usage: pxview-cli save [-h] --out OUT
```

| 参数 | 说明 |
|---|---|
| `--out` | Output .pxc file path (required) |

## load

```text
usage: pxview-cli load [-h] --file FILE
```

| 参数 | 说明 |
|---|---|
| `--file` | Input .pxc file path (required) |

## run

```text
usage: pxview-cli run [-h] --device DEVICE [--channels CHANNELS] [--rate RATE]
                      [--time TIME] [--samples SAMPLES] [--protocol PROTOCOL]
                      [--channel-map CHANNEL_MAP] [--option OPTION]
                      [--export EXPORT]
```

| 参数 | 说明 |
|---|---|
| `--device` | Device ID (required) |
| `--channels` | Digital channels |
| `--rate` | Sample rate |
| `--time` | Capture duration |
| `--samples` | Sample count |
| `--protocol` | Decoder protocol |
| `--channel-map` | Channel mapping: name=index |
| `--option` | Decoder option: key=value |
| `--export` | Export spec: format:path (e.g. csv:./output) |

## list-decoders

```text
usage: pxview-cli list-decoders [-h]
```

## dump-schema

```text
usage: pxview-cli dump-schema [-h] [--out OUT]
```

| 参数 | 说明 |
|---|---|
| `--out` | Output JSON file |
