# Python API 参考

McpClient 提供45个 MCP 工具的同名 Python 方法。Python 参数一般采用 snake_case，服务端 JSON 使用 camelCase；start_capture 的额外关键字参数直接传给服务端。

## 连接

```python
from pxview_automation import McpClient

with McpClient() as client:
    client.connect()
    print(client.tool_names)
```

完整服务端参数见 MCP 工具定义可通过 dump_schema() 导出。

## 工作模式

| Python 方法 | 用途 |
|---|---|
| `switch_work_mode(mode, timeout=None)` | 切换工作模式 |
| `get_work_mode(timeout=None)` | 查询当前模式 |
| `get_supported_work_modes(timeout=None)` | 查询支持模式 |

## 设备与通道

| Python 方法 | 用途 |
|---|---|
| `get_devices(include_simulation_devices=None, timeout=None)` | 列出设备 |
| `get_channels(timeout=None)` | 查询通道 |
| `refresh_device_list(timeout=None)` | 重新扫描设备 |
| `connect_device(device_id, timeout=None)` | 连接设备 |
| `disconnect_device(device_id=None, timeout=None)` | 断开设备 |

## 采集控制

| Python 方法 | 用途 |
|---|---|
| `start_capture(device_id=None, logic_device_configuration=None, capture_configuration=None, timeout=None, **extra)` | 启动采集 |
| `stop_capture(timeout=None)` | 停止采集 |
| `wait_capture(timeout_seconds=300.0, timeout=None)` | 等待完成 |
| `get_capture_status(timeout=None)` | 查询采集状态 |

## 会话与文件

| Python 方法 | 用途 |
|---|---|
| `list_sessions(timeout=None)` | 列出会话 |
| `create_session(name=None, device_id=None, file_path=None, timeout=None)` | 创建会话 |
| `destroy_session(session_id, timeout=None)` | 销毁会话 |
| `set_active_session(session_id, timeout=None)` | 切换活动会话 |
| `get_session_status(timeout=None)` | 查询会话状态 |
| `load_capture(filepath, timeout=None)` | 加载采集文件 |
| `save_capture(filepath, timeout=None)` | 保存采集文件 |
| `close_capture(timeout=None)` | 关闭采集数据 |

## 协议解码

| Python 方法 | 用途 |
|---|---|
| `list_analyzers(timeout=None)` | 列出解码器 |
| `get_analyzer_options(analyzer_name, timeout=None)` | 查询解码器选项 |
| `add_analyzer(analyzer_name, settings=None, device_id=None, analyzer_label=None, stack_on_analyzer_id=None, timeout=None)` | 添加解码器 |
| `remove_analyzer(analyzer_id, timeout=None)` | 移除解码器 |
| `get_analyzer_results(analyzer_id, start_sample=None, end_sample=None, max_count=1000, ann_class=None, timeout=None)` | 读取解码结果 |
| `get_active_decoders(timeout=None)` | 列出活动解码器 |
| `clear_all_decoders(timeout=None)` | 清空解码器 |
| `reconfigure_decoder(analyzer_id, options=None, channel_map=None, timeout=None)` | 重新配置解码器 |

## 参数配置

| Python 方法 | 用途 |
|---|---|
| `set_sample_config(sample_rate=None, sample_limit=None, time_base=None, collect_mode=None, repeat_interval=None, timeout=None)` | 设置采样参数 |
| `configure_channel(channel_index, enabled=None, name=None, timeout=None)` | 设置通道 |
| `configure_trigger(stage_count=None, config_json=None, source=None, slope=None, horiz_pos=None, holdoff=None, margin=None, channel=None, timeout=None)` | 查询或设置触发 |
| `configure_probe(channel_index, vdiv=None, coupling=None, vfactor=None, map_default=None, timeout=None)` | 查询或设置探头 |
| `configure_glitch_filter(channels=None, thresholds=None, modes=None, timeout=None)` | 配置毛刺滤波 |
| `configure_signal_invert(channels=None, invert_states=None, timeout=None)` | 配置信号取反 |
| `get_config(key, type, timeout=None)` | 读取通用配置 |
| `set_config(key, type, value, timeout=None)` | 写入通用配置 |
| `set_export_config(start_sample, end_sample, timeout=None)` | 设置导出范围 |

## 波形与测量

| Python 方法 | 用途 |
|---|---|
| `get_samples(channel_index, channel_type, start_sample=0, end_sample=None, timeout=None)` | 读取原始样本 |
| `find_next_edge(channel_index, from_sample, rising_edge=True, timeout=None)` | 查找边沿 |
| `find_pattern(from_sample, *, channel_index=None, pattern=None, channels=None, timeout=None)` | 查找信号模式 |
| `get_measurement_results(types=None, timeout=None)` | 查询测量结果 |
| `configure_cursors(action='get', sample_pos=None, index=None, timeout=None)` | 管理光标 |
| `configure_error_state(action='get', timeout=None)` | 查询或清除错误 |

## 数据导出

| Python 方法 | 用途 |
|---|---|
| `export_raw_data(format, directory, digital_channels=None, analog_channels=None, analog_downsample_ratio=1, iso8601_timestamp=False, timeout=None)` | 导出原始数据 |
| `export_data_table_csv(filepath, analyzer_id=None, *, radix_type=0, analyzers=None, iso8601_timestamp=False, timeout=None)` | 导出解码表 |

## Python 便捷方法

以下方法是 SDK 封装，不是额外的 MCP 工具。

| 方法 | 用途 |
|---|---|
| `get_sample_config(timeout=None)` | 通过 get_session_status 获取采样配置 |
| `get_decoder_class_names(decoder_name, timeout=None)` | 临时添加解码器并读取标注类别 |
| `get_cursors(timeout=None)` | 读取光标 |
| `add_cursor(sample_pos, timeout=None)` | 添加光标 |
| `remove_cursor(index, timeout=None)` | 移除光标 |
| `clear_cursors(timeout=None)` | 清空光标 |
| `get_samples_meta(channel_index, channel_type, start_sample=0, end_sample=None, timeout=None)` | 读取样本及范围元数据 |
| `unpack_logic_samples(data)` | 将位打包数据展开为 0/1 字节 |
| `dump_schema(filepath=None)` | 导出实时工具定义 |
| `get_demo_device()` | 查找演示设备 |
| `get_hardware_device()` | 查找硬件设备 |
| `get_devices_typed(include_simulation_devices=None, timeout=None)` | 设备类型化结果 |
| `get_channels_typed(timeout=None)` | 通道类型化结果 |
| `get_capture_status_typed(timeout=None)` | 采集状态类型化结果 |
| `get_sample_config_typed(timeout=None)` | 采样配置类型化结果 |
| `safe_capture_and_wait(device_id, logic_config=None, capture_config=None, wait_timeout=60.0)` | 采集并等待 |
| `ping()` | 检查服务连接 |
| `wait_for_server(timeout=60.0, interval=1.0)` | 等待服务可用 |
| `connect()` | 初始化连接 |
| `disconnect()` | 断开客户端连接 |

## PXView 高层接口

| 方法 |
|---|
| `add_decoder(protocol, channel_map=None, options=None, *, device_id=None, label=None, stack_on=None)` |
| `capture(device_id, *, channels=None, analog_channels=None, sample_rate=None, duration_s=None, sample_count=None, threshold_v=None, instant=False, trigger_channel=None, trigger_type=None, wait=True, wait_timeout_s=300.0)` |
| `capture_and_decode(device_id, protocol, channel_map, *, channels=None, sample_rate=None, duration_s=None, sample_count=None, decoder_options=None, wait_timeout_s=300.0)` |
| `capture_and_wait(device_id, *, channels=None, sample_rate=None, duration_s=None, sample_count=None, wait_timeout_s=300.0)` |
| `capture_typed(device_id, *, device_config, capture_config=None, wait=True, wait_timeout_s=300.0)` |
| `clear_decoders()` |
| `close()` |
| `connect()` |
| `disable_channel(index)` |
| `disconnect()` |
| `enable_channel(index)` |
| `export(format='csv', directory='.', *, digital_channels=None, analog_channels=None, analog_downsample_ratio=1, iso8601_timestamp=False)` |
| `export_decoder_table(filepath, analyzer_id, *, radix_type=0, iso8601_timestamp=False)` |
| `find_device(demo=False, hardware=False, driver=None)` |
| `get_analog_samples(channel, start=0, count=None)` |
| `get_channels()` |
| `get_decoder_results(analyzer_id, *, max_count=1000)` |
| `get_demo_device()` |
| `get_logic_samples(channel, start=0, count=None, *, unpack=False)` |
| `get_logic_samples_meta(channel, start=0, count=None)` |
| `get_sample_rate()` |
| `get_status()` |
| `get_status_typed()` |
| `list_active_decoders()` |
| `list_decoders()` |
| `list_devices(include_sim=False)` |
| `list_devices_typed(include_sim=False)` |
| `load(filepath)` |
| `save(filepath)` |
| `scan_devices()` |
| `set_sample_rate(rate)` |
| `stop_capture()` |

## PXViewProcess 后台进程

```python
from pxview_automation import PXViewProcess, McpClient

with PXViewProcess(exe_path="C:/PXView/PXView.exe") as proc:
    with McpClient(url=f"http://127.0.0.1:{proc.port}/mcp") as client:
        client.connect()
        print(client.get_devices(include_simulation_devices=True))
```

退出上下文后，进程管理器停止自己启动的后台进程。

## 采集参数与返回数据

采集模式 captureMode 支持 single、manual、repeat、loop；硬件模式 channelMode 支持 Buffer、Stream。Stream 忽略时长和采样点限制，必须主动停止。已建立会话时省略 device_id。触发使用 configure_trigger 单独设置。逻辑样本为 LSB-first 位打包格式，使用 get_samples_meta 确认 first_sample、sample_count 和 truncated；不要把返回字节数当作采样点数。

## 异常处理

PxvError 是 SDK 异常基类；McpError 表示工具错误，McpConnectionError 表示连接失败，ProcessError 表示后台进程管理错误，ConfigError 表示参数无法映射到当前接口。
