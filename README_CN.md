# vLua

[English](README.md) | [中文说明](README_CN.md)

[<img src="https://img.shields.io/github/license/esrrhs/vLua">](https://github.com/esrrhs/vLua)
[<img src="https://img.shields.io/github/languages/top/esrrhs/vLua">](https://github.com/esrrhs/vLua)
[<img src="https://img.shields.io/github/actions/workflow/status/esrrhs/vLua/ccpp.yml?branch=master">](https://github.com/esrrhs/vLua/actions)

把 Lua VM 内部 C 函数的 CPU 消耗精确归因到 Lua 源码行。

## 简介

perf 能看到 `luaH_getshortstr` 占 13% CPU，但看不到是哪些 Lua 代码在贡献这 13%。**vLua** 只在目标 C 函数占用 CPU 时采样，并把样本归因到 Lua 源码位置，同时输出完整调用栈。

## 特性

- **精准**：SIGPROF 定时采样 + PC 范围判断，只在目标 C 函数执行时捕获 Lua 调用栈
- **轻量**：100Hz 采样下 overhead ≈ 0.03%，可长期常开
- **安全**：signal handler 内就地解析，ring buffer 只存值类型；SIGSEGV trampoline 兜底，热更期间不会崩
- **兼容**：输出 [pLua](https://github.com/esrrhs/pLua) 格式的 `.pro` 文件（含 CPU v2 元数据），可直接用 pprof、[火焰图](https://github.com/brendangregg/FlameGraph) 工具链分析
- **灵活**：目标函数名作为参数传入，可以分析任意 Lua VM 内部 C 函数
- **多 VM**：每个 `lua_State` 有独立的 profiler session，停其中一个不会影响其他

## 平台与 Lua 版本

- **仅支持 Lua 5.3.x。** 头文件与测试解释器为内置的 **Lua 5.3.6** 私有 VM 结构体（`lobject.h` / `lstate.h`）。宿主进程必须使用匹配的 5.3.x 布局。**Lua 5.4 不在本次支持范围**，`start()` 会直接拒绝。
- **官方支持平台为 Linux**（SIGPROF / `ITIMER_PROF` + ELF 符号查找）。CI 跑在 `ubuntu-latest`。其他 Unix 未测试，没有 Windows 移植。

## 编译

CMake 会自动解压 `dep/lua-5.3.6.tar.gz`。

```shell
./build.sh
# 或：
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

产物：

- `bin/libvlua.so` — 采样动态库
- `bin/vlua` — profile 转换工具（需本机有 Go）
- `build/lua/lua53` — 与头文件匹配的 Lua 5.3.6 解释器（用于测试）

## 测试

```shell
ctest --test-dir build --output-on-failure
# 转换工具测试（有 Go 时也会编进 ctest）：
cd tools && go test
```

已注册的测试包括热点排序断言（`test_getstr`、`test_vlua`）、函数名恢复（`test_funcname`）、会话 API 与错误路径（`test_api`）、两个 `lua_State` 互不影响（`unit_test`），以及热更安全（含压力测试）。压力测试里崩溃即失败。

`test/bench_vlua.lua` 是可选的本地开销实验，**不进入 CI**（统计结果不适合做通过/失败门槛）：

```shell
cd test
../build/lua/lua53 bench_vlua.lua
```

## 使用

### 修改 Lua 代码

```lua
local v = require "libvlua"

-- 参数1：要采样的 C 函数名
-- 参数2：采样结果文件（pLua 兼容的 CPU v2 .pro）
-- 参数3（可选）：采样间隔，毫秒（默认 10）
v.start("luaH_getshortstr", "call.pro")
-- 或：v.start("luaH_getshortstr", "call.pro", 5)

do_some_thing()

-- 结束采样，返回文本摘要报告
local text, err = v.stop()
print(text)

-- 每个 lua_State 一套会话 API
local st = v.status()       -- running, target, output, interval_ms, samples, ticks, hits, backend, config
v.set_config({ cpu_interval_ms = 5 })  -- 影响之后的 start()
local cfg = v.get_config()
v.close()                   -- 如有必要先 stop，再释放 session
```

`start()` 成功返回 `0`，失败返回 `nil, error`（目标 C 函数找不到、符号被 strip、Lua 版本或 VM 布局不匹配、重复 start、SIGPROF 间隔冲突等）。`stop()` 成功返回文本报告，失败返回 `nil, error`。

每个 `lua_State` 有独立 session，可以同时给两个 VM 采样；因为 `ITIMER_PROF` 是进程级的，它们必须使用相同的采样间隔。会话**不是 OS 线程安全的**：API 调用和 VM 执行需要在同一线程（与 pLua 相同）。SIGPROF handler 中不会调用 Lua API、不会分配内存、也不会加锁。

默认间隔 10ms（100Hz），也可通过 `v.start(..., interval_ms)`、`v.set_config` 或环境变量 `VLUA_CPU_INTERVAL_MS` 修改。

### 用 [hookso](https://github.com/esrrhs/hookso) 注入

`lrealstart` / `lrealstop` 的签名保持兼容：

```shell
# a) 获取进程中的 lua_State 指针，比如进程的 xxx.so 调用了 lua_settop(L)，取第一个参数
./hookso arg $PID xxx.so lua_settop 1
# 输出: 123456

# b) 加载 libvlua.so
./hookso dlopen $PID ./libvlua.so

# c) 开启采样，等价于 lrealstart(L, "luaH_getshortstr", "./call.pro")
./hookso call $PID libvlua.so lrealstart i=123456 s="luaH_getshortstr" s="./call.pro"

# d) 关闭采样，等价于 lrealstop(L)
./hookso call $PID libvlua.so lrealstop i=123456
```

## 可视化与工具

`tools/` 目录用于把 `.pro` 采样数据转换成火焰图 SVG、调用图和现代 pprof proto。

### 可选依赖

- **FlameGraph**：本地或 `PATH` 中没有时，`show.sh` 会从 GitHub 自动下载 `flamegraph.pl`。CentOS/RHEL 可能需要 `yum install perl-open`。
- **Graphviz**（调用图 PNG）：`sudo apt install graphviz` / `sudo yum install graphviz`
- **pprof**（调用图 DOT/PNG）：`go install github.com/google/pprof@latest`（较新的 Ubuntu 已移除 `google-perftools` apt 包）

### 生成可视化

```shell
cd tools
./show.sh ../test

# 或直接调用转换工具：
../bin/vlua -i ../test/getstr.pro -proto getstr.pb.gz -pprof getstr.prof -flame getstr.fl
go tool pprof -top getstr.pb.gz
```

会生成：

- `<name>.fl`：折叠调用栈
- `<name>.svg`：可交互火焰图
- `<name>.prof`：旧版符号化 pprof profile
- `<name>.pb.gz`：gzip `profile.proto`，可供现代 `go tool pprof` 直接读取
- `<name>.dot` / `<name>.png`：调用图（需 pprof + graphviz）

`show.sh` 会优先使用 CMake 产出的 `bin/vlua`，否则在有 Go 时现场编译 `tools/vlua`。转换工具没有第三方 Go 依赖。旧版（无 v2 头）`.pro` 仍可解析，`-pprof` / `-flame` 可用；`-proto` 需要 v2 CPU profile（vLua 默认就写这个格式）。

## 示例

模拟 table get-by-string 热点场景（深嵌套 `player.role.battle.stat.kill` 等链式访问），采样 `luaH_getshortstr`：

#### 调用图

![image](test/getstr.png)

#### `v.stop()` 返回的文本摘要

```
Top hotspots (source:line -> count, pct of analysable)
   count       pct  location
     152    31.67%  @test_getstr.lua:24     -- calc_damage: player.role.battle.weapon.damage = ...
     131    27.29%  @test_getstr.lua:36     -- update_kill: player.role.battle.stat.kill = ...
      63    13.12%  @test_getstr.lua:49     -- update_pos: player.role.pos.y = ...
      57    11.88%  @test_getstr.lua:48     -- update_pos: player.role.pos.x = ...
      ...
```

## 注意事项

- 在优化编译的 Lua 里，`luaH_getshortstr` 这类小函数常被**内联**进 `luaH_get` / `luaH_getstr`。如果 `start()` 成功但报告命中为 0，请改采仍然保留独立符号的调用者（`nm <binary> | grep luaH_get`）。CI 里的归因测试因此使用 `luaH_get`。
- 二进制不要 `strip`，`luaH_getshortstr` 等 static 符号只在 `.symtab` 中  
  验证：`nm <binary> | grep luaH_getshortstr`
- 热更期间可以常开，不会崩（三层防护：值类型 Sample + 指针校验 + SIGSEGV trampoline）
- session 绑定到 `start()` 时传入的 `lua_State*`（coroutine 是另一个 state）
- 头文件与测试解释器为 Lua **5.3.6**，不支持 Lua 5.4

## 其他

[lua全家桶](https://github.com/esrrhs/lua-family-bucket) · [pLua](https://github.com/esrrhs/pLua) · [hookso](https://github.com/esrrhs/hookso)

## License

MIT
