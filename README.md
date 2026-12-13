# bfpp

C11 Brainfuck++ 编译器与字节码 VM，无第三方依赖。支持变量、数组、表达式、控制流和递归函数；数值按 uint8 回绕。

## 使用

```sh
make
./bfpp examples/fib.bfpp
./bfpp check examples/fib.bfpp
./bfpp build examples/fib.bfpp -o fib.bfc
./bfpp exec fib.bfc
./bfpp disasm fib.bfc
```

Windows 使用 GNU Make：`mingw32-make`，生成 `bfpp.exe`。

默认开启 x86-64 JIT，不适用时自动回退 VM；`--no-jit` 手动关闭。`--help` 查看全部选项；`--stats` 显示耗时，`-t` 跟踪指令，`-O0` 关闭 BF 优化。`--tape N` 设置纸带大小，`--max-steps N` 限制执行步数；`-` 读取 stdin 源码，`build -o -` 输出字节码。

## 开发

测试和基准需要 Python 3.8+：

```sh
make test
make test-vm
make test-jit
make verify
make bench
make bench-jit
# 无 make 时：python tests/run_tests.py ./bfpp.exe
```

`verify` 构建隔离的正常、无 JIT、参考解释器、预算耗尽、分配失败和执行内存失败变体；Linux 可运行 `python3 tests/verify.py --sanitize` 增加 ASan/UBSan 检查。

优化保留 v1 字节码：AST 使用分块节点池，字节码分块读写；执行计划缓存循环中的字面量，JIT 在基本块内消除临时值栈读写，并原生执行数组、纸带和显式调用帧。大帧调用使用 VM 的 libc 清零路径，函数主体和返回仍可原生执行。执行计划预算 64 MiB，原生代码预算 16 MiB；超限或可选分配失败时回退。跟踪和步数限制仍执行原始指令。

性能对比必须使用相同构建参数、相同执行模式。`benchmark.py` 默认预热 3 次、交错采样 21 次，`--json` 保存原始样本及二进制哈希。不要把当前 VM 当作旧版默认 JIT 的替代基线。

```sh
python tests/prepare_baseline.py --ref ff3736d --out .cache/perf-baseline
make measure
# Windows 路径加 .exe；Linux 的 Python 命令使用 python3
python tests/benchmark.py ./bfpp --baseline .cache/perf-baseline/bfpp --json .cache/end-to-end.json
python tests/performance.py build/default/measure --baseline .cache/perf-baseline/measure --candidate-cli ./bfpp --baseline-cli .cache/perf-baseline/bfpp --json .cache/phases.json
```

进程内工具单独测量编译、加载、保存、执行准备及执行主体，并记录峰值 RSS。基线工具只插入条件编译的阶段计时，不开启 VM 步数统计；原始源码哈希及编译命令保存在本地。`performance.py --no-jit` 单独检查解释器回归。测试数据和输出校验保持固定，不因候选版本成绩而删除负载。

源码按职责位于 `src/`，公共接口位于 `include/bfpp/`。语法见 [examples](examples)。许可证：[MIT](LICENSE)。
