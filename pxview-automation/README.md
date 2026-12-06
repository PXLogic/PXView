# 自动化工具使用指南

## 安装

在 pxview-automation 源码目录执行：

```powershell
python -m pip install -e .
```

需要 Python 3.8 或更高版本，无额外运行时依赖。

## 三种自动化入口

| 入口 | 用途 |
|---|---|
| McpClient | 调用45个 MCP 工具，精确控制采集与配置 |
| PXView | 高层采集、解码和导出封装 |
| pxview-cli | 终端及批处理脚本 |

## 服务连接

启动 PXView 图形界面中的 MCP 服务，或运行 PXView.exe --headless。默认地址为 http://127.0.0.1:10110/mcp。

先查询设备，再建立会话、选择工作模式和配置参数。采集完成后可读取波形、解码结果并导出文件。

## 技术参考

通过 Python 的 dump_schema 方法或 CLI 的 dump-schema 命令，可获取运行中服务的完整工具参数定义。
