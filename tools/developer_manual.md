# PXView 离线开发手册

软件中的「帮助 → 开发手册」打开本机 MCP HTTP 服务的 /manual/ 路由（默认 http://127.0.0.1:10110/manual/）。使用完整 Fumadocs 静态导出，包括 React、样式、交互教程、搜索、图表及已发布的多语言页面，无需联网或 Node.js 运行时。

## 自动构建和发布

PXView Build 工作流（.github/workflows/build.yml）中的 developer-manual job 自动检出 PXLogic/PXView-Docs，默认使用 main 分支，按锁文件安装依赖，再以 NEXT_PUBLIC_BASE_PATH=/manual 构建完整站点。手动运行工作流时，可通过 docs_ref 输入指定文档分支、标签或提交 SHA；实际使用的文档提交记录在 job summary 中。

文档只构建一次，生成 pxview-developer-manual artifact，由同一工作流的 Linux、macOS、Windows 安装包任务下载并解压安装。各平台安装步骤验证 HTML、静态资源、搜索索引和交互教程页面，Windows 额外检查最终打包目录。构建或验证失败时不发布缺失文档的安装包。

doc/developer-manual.zip 是生成产物，已被 Git 忽略，不需要提交或手动更新。普通 PXView 构建不依赖 Node.js。修改文档仓库并推送后，下次 PXView 构建自动使用更新后的 main；文档发布本身不会触发 PXView 软件发布。

## 本地开发

若需要在本地测试完整手册，在文档仓库安装依赖后，从 PXView 根目录执行：

```bash
python tools/export_developer_manual.py pxview-docs doc/developer-manual.zip
```

已有以 /manual 为 basePath 的 out/ 时可添加 --no-build，脚本完整保留所有静态文件，不提取 HTML 或删减 JavaScript。

CMake 配置 PXVIEW_DEVELOPER_MANUAL 支持：

- AUTO（默认）：有 ZIP 则打包，否则允许纯源码编译。
- ON：必须存在 ZIP，正式安装包 CI 使用此模式。
- OFF：不打包手册，release-ci.yml 的代码测试、ASan、TSan 和 Clang-Tidy 使用此模式。

CMake 解压归档到 build.dir/developer-manual，并安装至对应平台的应用数据目录。HTTP 服务仅监听本机，文档路由只读；软件需要保持运行。

## 验收

在实际安装包中离线打开手册，测试搜索、导航、主题、语言切换、Mermaid、交互实验和下载资源；确认 MCP JSON-RPC、WebUI 不受影响。路径越界返回 403，缺失文件返回 404，文档路由 POST 返回 405。
