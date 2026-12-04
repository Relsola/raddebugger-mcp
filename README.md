# RAD Debugger MCP

Windows x64 本地调试桥接器，目前处于 Alpha。MCP 宿主通过 stdio 调用 C23 服务，服务通过本机 IPC 操作 RAD Debugger。支持启动后台会话、接入已有 GUI 会话，以及在同一调试会话中显示或隐藏窗口。

## 调试能力

- 从入口启动，设置源码或地址断点，运行到指定源码行，执行源码和指令级单步。`run_to_line` 的临时断点按 RAD 当前所选线程过滤。托管会话可以重启目标。
- 按页查看线程、模块、断点和调用栈。`debug_stack` 支持指定线程索引，`debug_select_frame` 在 RAD 当前线程上选择物理栈帧。
- 用 `debug_eval_many` 在一个停点读取最多 8 个表达式。按输入顺序逐项查看值和错误。支持 `memory_status` 的 RAD 报告 `pending` 时，MCP 使用同一 `stop_id` 限时复读。`resample=true` 可主动比较两次读值。

已在 RAD Debugger 0.9.30 Alpha 验证。需要内存就绪回报和自动复读时，请使用包含 `memory_status` 补丁的 RAD 构建。 [RAD Debugger 补丁](https://github.com/Relsola/raddebugger/commit/0e029674523dd2af10fd80e49f2ea6a8d08aa4fe)

后台会话可以隐藏 RAD 窗口。Windows 在启动被调控制台程序时仍可能分配终端窗口，`stdin_file` 用于输入重定向。 [Windows 控制台创建机制](https://learn.microsoft.com/en-us/windows/console/creation-of-a-console)

## 构建

安装 LLVM Clang、Visual Studio 的 C++ 工具和 Windows SDK。在 x64 Developer PowerShell 中打开仓库目录，确保 `clang.exe` 在 PATH 里，然后构建 Release。

```powershell
cmd /d /c build.bat Release
```

Release 使用 `-O2 -DNDEBUG` 和 Microsoft `link.exe`，生成 `build/release/raddbg-mcp.exe` 和对应的 PDB。日常调试可以用 `build.bat Debug`，它使用 `-O0` 和 RAD Linker，产物位于 `build/`。将 `radlink.exe` 加入 PATH，或设置 `RADLINK_EXE` 指向它的完整路径。

项目随附 yyjson 0.13.0 的两个源文件和 MIT 许可证。 [yyjson 0.13.0](https://github.com/ibireme/yyjson/releases/tag/0.13.0)

- `src/mcp.c` 实现 JSON-RPC 和工具参数校验。
- `src/rad/` 管理调试会话，解析 RAD 的 Metadesk 响应。
- `src/platform/` 处理 Win32 子进程、管道和本机 TCP 监听者。

## 接入 Codex

将下面的配置加入 Codex 的 `config.toml`，把两条路径改成你的 MCP 构建产物和 RAD Debugger 的绝对路径。 [Codex MCP 文档](https://learn.chatgpt.com/docs/extend/mcp?surface=cli)

```toml
[mcp_servers.raddebugger]
command = 'C:/Tools/raddebugger/raddbg-mcp.exe'
args = ['--raddbg', 'C:/Tools/raddebugger/raddbg.exe']
```

每次 `debug_launch` 默认选择空闲端口，返回本次会话的 `ipc_addr`。不同 MCP 进程分别托管各自的 RAD 实例。`debug_close` 或 MCP 退出时会释放所属实例和端口。需要固定端口时，在 MCP 启动参数中指定 `--port <端口>`。`debug_connect` 独立接入手动打开的实例，默认 `7423`。连接已有实例时，配置的 `--raddbg` 应指向那个实例的可执行文件。`RADDBG_EXE` 也可以供未指定 `--raddbg` 的服务定位二进制。

## 运行测试

测试需要 Python 3。先将 `$rad` 设为 RAD Debugger 的本机路径。Debug 构建作为被调目标，保留自测需要的源码行和局部变量。

```powershell
$rad = 'C:/Tools/raddebugger/raddbg.exe'
cmd /d /c build.bat Debug
python tests/self_debug.py --rad $rad
```

自测通过实际 stdio 消息操作 RAD，覆盖源码和地址断点、栈帧求值、运行到行、指令单步、重启、只读接入和端口回收。并行测试使用两个独立 MCP 进程。加上 `--gui` 可以检查显示和隐藏 RAD 窗口。

验证 Release 服务时，使用 Debug 构建作为被调目标，供自测核对源码行和局部变量。

```powershell
cmd /d /c build.bat Release
python tests/self_debug.py --exe build/release/raddbg-mcp.exe --target build/raddbg-mcp.exe --rad $rad
```

使用带 `memory_status` 补丁的 RAD 运行求值回归。测试覆盖旧缓存、真实空串、受保护的内存和复读期间的停点变化。

```powershell
python tests/eval_memory.py --rad $rad
```
