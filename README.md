# ClearRoute

ClearRoute 是一个用于 Windows 的代理图形化界面，基于 C++17 与 Win32 / Direct2D 编写，配合 **Mihomo (Clash Meta)** 内核与 **ProxiFyre** 使用。

## 主要应用场景

在 Windows 上使用代理时，只开系统代理往往覆盖不到部分桌面客户端与命令行工具；而直接开全局 TUN 不仅会影响本机其他软件或内网服务，还会让大量本应直连的流量先经过代理内核，产生额外的无效并发与连接开销。

ClearRoute 在两者之间提供了按进程接管的**应用白名单**模式：仅让白名单内的程序进入代理链路，兼顾进程级隔离分流与降低直连流量经过内核产生的无效并发（支持按程序区分 `TCP+UDP` 或 `仅 TCP`，以及单程序独立路由），同时保留常规的系统代理、原生 TUN 切换、订阅/节点/分流规则/连接管理，以及可选的 `--mcp` 诊断接口。

## 前置依赖

- 使用**应用白名单**模式需预先安装 [Windows Packet Filter (ndisapi) 驱动](https://github.com/wiresock/ndisapi/releases)。

## License

[MIT](LICENSE)
