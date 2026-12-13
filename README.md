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
make bench
make bench-jit
# 无 make 时：python tests/run_tests.py ./bfpp.exe
```

源码按职责位于 `src/`，公共接口位于 `include/bfpp/`。语法见 [examples](examples)。许可证：[MIT](LICENSE)。
