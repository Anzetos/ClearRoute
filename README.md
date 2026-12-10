# ClearRoute

ClearRoute 是一个用于 Windows 的代理图形化界面，基于 C++17 与 Win32 / Direct2D 编写，用来配合 **Mihomo (Clash Meta)** 内核和 **ProxiFyre** 使用。

## 主要应用场景

在 Windows 上使用代理时，常见两难：
- 只开**系统代理**，部分桌面客户端、终端工具或非 HTTP 流量不会走代理；
- 直接开全局 **TUN**，又会影响本机其他不需要代理的软件或内网服务。

ClearRoute 的主要用途是在这两者之间提供一个按进程接管的**应用白名单**方案（通过 ProxiFyre 仅接管指定程序，支持按程序区分 `TCP+UDP` 或 `仅 TCP`，也可为单个程序指定独立订阅或节点），同时保留常规的系统代理、原生 TUN 切换以及订阅、节点、分流规则和连接管理。

另外提供 `--mcp` 模式，可作为只读诊断/受控调参的 stdio MCP 服务接入 AI Agent，用于排查代理连通性问题。

## 目录结构

```text
├── assets/
│   └── ClearRoute.ico      # 应用与托盘图标
├── native/
│   ├── build.ps1           # 编译、单元测试与打包脚本
│   ├── resources/          # Win32 资源与 DPI Manifest
│   ├── src/
│   │   ├── core/           # 内核管理、白名单编排、订阅与 MCP
│   │   ├── ui/             # Win32 / Direct2D 界面
│   │   └── main.cpp        # 入口
│   ├── tests/              # 核心单元测试
│   └── third_party/        # nlohmann/json
├── LICENSE
└── README.md
```

## 构建方式

依赖 Windows x64 与 MinGW-w64 (`g++` 支持 C++17、`windres`)：

```powershell
# 运行单元测试
powershell -NoProfile -ExecutionPolicy Bypass -File native\build.ps1 -TestsOnly

# 编译可执行文件（输出到 native\build\ClearRoute.exe）
powershell -NoProfile -ExecutionPolicy Bypass -File native\build.ps1

# 清理编译并打包 Release（输出到 releases\ClearRoute-v1.0.0-win-x64\ 与 .zip）
powershell -NoProfile -ExecutionPolicy Bypass -File native\build.ps1 -Release
```

## 运行依赖

将以下外部组件放在 `ClearRoute.exe` 同级的 `bin/` 目录中（Mihomo 也可在程序主页直接下载）：

- `bin/mihomo.exe` — [Mihomo](https://github.com/MetaCubeX/mihomo/releases) Windows amd64 内核
- `bin/proxifyre/` — [ProxiFyre](https://github.com/wiresock/proxifyre/releases)（仅白名单模式需要，依赖 [Windows Packet Filter 驱动](https://github.com/wiresock/ndisapi/releases)）

配置与订阅数据默认保存在同级 `data/` 目录。

## MCP 配置示例

```json
{
  "mcpServers": {
    "clearroute": {
      "command": "C:\\path\\to\\ClearRoute.exe",
      "args": ["--mcp"]
    }
  }
}
```

## License

[MIT](LICENSE)
