<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/ebi-logo-dark.svg">
    <img src="docs/brand/ebi-logo.svg" alt="Ebi logo" width="240">
  </picture>
</p>

# Ebi

Ebi is an experimental statically typed language with Erlang syntax. Its C++26 compiler uses LLVM to compile ahead of time to native object files for Linux x86-64. [Rocq](docs/rocq.md) checks dependent types and proofs. Ebi also uses Iris to verify supported memory contracts.

The [language specification](spec/README.md) describes the design and its [implementation stages](spec/README.md#stages). See [implementation and verification status](docs/status.md) for available features, test suites, and current limits.

## Build and run your first program

On Linux x86-64, install CMake 3.28 or later, Ninja, Clang 21 or GCC 15, GMP with its C++ bindings, and the LLVM 21.1 headers, CMake configuration, and shared library. If LLVM is outside the default search path, pass `-DLLVM_DIR=/path/to/lib/cmake/llvm` when configuring the build. The default tests also require Python 3.10 or later, Clang 21, and the LLVM tools. To build without tests, add `-DBUILD_TESTING=OFF`.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
build/native/ebi check examples/demo.ebi
build/native/ebi build examples/demo.ebi
clang++-21 -std=c++20 examples/demo_main.cpp out/demo.o -o build/demo
build/demo
```

The last command should print `42`. By default, `build` writes `out/demo.o` and `out/demo.abi.json`. The [host program](examples/demo_main.cpp) allocates a result slot according to the ABI and checks the return status.

For a [standalone executable](docs/standalone.md), use the runtime archive that was built with this compiler. The same program prints `42` when launched directly.

```sh
build/native/ebi build examples/demo.ebi --standalone \
    --link-runtime build/native/src/runtime/libebi_runtime.a -o out/demo
out/demo/demo.run
```

The compiler provides three commands, `check`, `verify`, and `build`. You can build ordinary modules with no proof obligations directly.

To install Ebi in a separate directory, run `cmake --install build/native --prefix "$PWD/build/install"`. This installs `bin/ebi`, `lib/libebi_runtime.a`, and three C headers under `include/`. For programs that use resources, see the [runtime linking instructions](src/runtime/README.md).

## Inspect the compiler's results

```sh
build/native/ebi check examples/effects/effect_demo.ebi --dump-core
build/native/ebi check tests/flow_demo.ebi --dump-core --dump-runtime
build/native/ebi verify examples/demo.ebi
build/native/ebi check tests/drop_cases/packet.ebi --emit-interface -o build/interfaces
```

- `--dump-core` shows source signatures, type bindings, permissions, callback requirements, [inferred effects](docs/contracts.md#inferred-effects), specializations, and proof obligations. In the example, `saved/0` constructs a function value with `now=∅`. Invoking that value has the effect `result.call={receive}`.
- `--dump-runtime` shows the operations and control flow that remain after erasure, including the values live at each suspension point. [Proofs and erasure](docs/proofs.md) explains when the compiler preserves argument evaluation.
- `--emit-interface` packages the library's **complete source code** and a normalized summary in an `.ebii` file. The base format is v2. Batches that include uninitialized allocations, checked buffer inputs, typed heap objects, or update summaries use v3. A package with a memory contract uses [v4](docs/interfaces.md#memory-replay) and requires consumers to repeat the Iris check. Rebuild invalidated libraries and their clients together from source. `check --emit-interface` publishes checked source alone. `build --emit-interface` also publishes native objects. Clients load and revalidate the package with `-I build/interfaces`. See [separate compilation and resource transfer](docs/interfaces.md).
- `build -o build/release --emit-rocq build/release/Model.v` publishes the model and build artifacts together. A failure leaves the last successful release intact. To inspect the original proposition when a proof fails, use `verify --emit-rocq Model.v` or put the diagnostic file outside the build output directory.

## Optimizing a native build

[Verify scalar and record entry contracts, select a CPU implementation, and compare LTO and profile-guided builds](docs/native-optimization.md). The [integer vector example](docs/index-specialization.md) shows how a proof of length selects a private implementation while retaining the generic entry.

## Native variants and external inputs

Use [the variant examples](docs/variants.md) to compare `case`, `maybe` and a specialized generic bind. The LLVM reports show which calls were specialized, which tags survived optimization and how private arguments cross a call. An [explicit integer adapter](docs/interfaces.md#host-integer) also lets a host supply an untrusted value to a guarded index operation.

## Typed heap objects and updates

The [heap example](examples/heap/heap_demo.ebi) reads a snapshot, transfers ownership to `replace/2`, then takes back the updated object and consumes it.

```sh
build/native/ebi check examples/heap/heap_demo.ebi --dump-core --dump-runtime
build/native/ebi build examples/heap/heap_demo.ebi -o build/heap-demo
clang++-21 -std=c++20 -Isrc/runtime examples/heap/main.cpp \
    build/heap-demo/heap_demo.o build/native/src/runtime/libebi_runtime.a \
    -pthread -o build/heap-host
build/heap-host
```

The [example host](examples/heap/main.cpp) prints `{ok,{41,42}}` with the default quota. `X := E` creates a new immutable binding. The first failing `?=` in a `maybe` block returns the entire right-hand value from the block. See [typed heap objects, binding versions, and conditional matching](docs/heap-updates.md) for usage, native checks, and the guarantees you can require for a single update under controlled conditions.

On Linux x86-64, the `native` preset also lets you check the modules in a batch against the production runtime from the same build. The following command publishes `heap_demo.so` and [`heap_demo.link.json`](docs/heap-updates.md#linked) while retaining the `.o` and `.abi.json` files.

```sh
build/native/ebi build examples/heap/heap_demo.ebi --backend llvm -O2 \
    --link-runtime build/native/src/runtime/libebi_runtime.a -o build/heap-linked
```

The [placement example](examples/heap/placement.ebi) demonstrates `heap:new(V)`, `heap:alloc(N)`, and `arena:zalloc(A,N)`. Write to raw bytes from `alloc` before reading them. `zalloc` returns zeroed memory, as does the existing `ebi_mem:alloc`. Use `cmake --preset no-gc` to configure a build without the moving byte heap. For stack allocation, write `stack:hint(Expr)` directly, with no extension declaration. See [storage options and limits](docs/heap-updates.md#placement).

## Try Rocq and Iris

On supported Linux x86-64 systems, you can rebuild the [pinned toolchain](tools/rocq/README.md). The examples below check a source arithmetic proposition, the capacity and release of a local allocation, and a typed heap update.

```sh
python3 -B tools/rocq/toolchain.py install build/rocq
cmake --preset iris
cmake --build --preset iris --parallel 4
build/ri-iris/ebi verify examples/arithmetic.ebi --model --emit-rocq build/Arithmetic.v
build/ri-iris/ebi verify examples/vectors.ebi --model
build/ri-iris/ebi verify tests/rocq/local_size.ebi --prover rocq \
    --verify-memory tests/rocq/local_size.memory --dump-core
build/ri-iris/ebi verify examples/heap/heap_demo.ebi --prover rocq \
    --verify-memory examples/heap/swap.memory --dump-core
```

`--prover rocq` is the default. `--model` evaluates the verified entry point in the arithmetic example and should print `42`. The vector example returns `[{1,3},{2,2},{3,1}]`. See [all six total examples](docs/rocq.md#model-examples). For other builds, set the toolchain location with `-DEBI_ROCQ_ROOT=/path/to/toolchain` or specify the tools with `EBI_ROCQ` and `EBI_ROCQCHK`. Verification fails if tools are missing, a check fails, or the program falls outside the supported subset. See the [verification guide](docs/rocq.md).

## Run the tests

```sh
ctest --preset native --parallel 3
cmake --preset gcc
cmake --build --preset gcc --parallel 4
ctest --preset gcc --parallel 3
# After installing the full verification toolchain and building the iris preset above
ctest --preset iris
```

The `asan` preset enables ASan and UBSan and requires the matching Clang sanitizer runtime. See [regression tests](tests/README.md) for the complete procedure and report locations.

## LLVM AOT prototype

The default options are `--backend llvm` and `--llvm-target linux-x86_64`. The `native` and `clang` presets both include the [native resource C ABI](src/runtime/README.md). Use the `llvm` preset for computations that can run without the Ebi runtime.

```sh
cmake --preset llvm
cmake --build --preset llvm --parallel 4
build/llvm/ebi build benchmarks/ebi/bench_sum.ebi --backend llvm -O3 --emit-llvm --emit-asm -o build/sum
ctest --preset llvm --parallel 3
```

The [native benchmarks](benchmarks/native/README.md) explain how to link, compare, and measure programs. Modules that require the runtime receive a target capability diagnostic under this preset.

## From a library to a native executable

This example links the packaged `packet:encode/1` into the caller. The C++ host declares the entry point according to `relay.abi.json` and links against the production runtime.

```sh
cmake --preset native
cmake --build --preset native --parallel 4
build/native/ebi check tests/drop_cases/packet.ebi --emit-interface -o build/interfaces
build/native/ebi build examples/consumer/relay.ebi -I build/interfaces --allocation-report -o build/relay
clang++-21 -std=c++2c -Isrc/runtime examples/consumer/relay_main.cpp build/relay/relay.o build/native/src/runtime/libebi_runtime.a -pthread -o build/run-relay
build/run-relay 3
ctest --preset native -R '^(native_library|llvm_resources|native_.*)$'
```

The host should print `EBI`. Change the last argument from 3 to 2 to leave too little quota for a three-byte packet. The entry point then reports a match failure. The zero direct transfer cost in `build/relay/relay.allocation.json` applies only to the checked `deliver/1`. Creating and freezing the packet still incur allocation and copying costs.

## Synchronous execution and resumption on the owning fiber

Use the `native` preset above to run the [example that waits for a message](docs/native-stack.md). A function that may suspend keeps its own region objects and retained caller result slots on the process data stack. Values needed across `receive` or `erlang:yield/0` occupy stable frame slots. The runtime can resume from those slots without copying a native stack or packing a payload. A proven synchronous callee can use the worker's native stack for nonescaping local objects before or after a wait when scheduling, work and space permit. Another thread can deliver a message. Only the original system fiber can resume or retire the process. [Process groups](docs/standalone.md#process-groups) use a local queue with no work stealing.

```sh
build/native/ebi build examples/stack/worker.ebi --backend llvm --emit-llvm --opt-report --allocation-report -O3 -o build/worker
clang++-21 -std=c++20 -Isrc/runtime examples/stack/main.cpp build/worker/worker.o build/native/src/runtime/libebi_runtime.a -pthread -o build/run-worker
build/run-worker
```

Both modes should report `result=6` and `remaining=0`. With sufficient headroom the nonpreemptive run reports `process=1 native=2`. The preemptive run reports `process=3 native=0`. The [measurement guide](benchmarks/native/stack/README.md) covers ordinary calls, stack placement, yields and complete wait cycles.

## Further reading

[Callbacks and permissions](docs/contracts.md) · [Generics and behaviors](docs/generics.md) · [Tuple expansion](docs/tuple-expansion.md) · [Derived functions](docs/derive.md) · [Machine numbers](docs/numbers.md) · [Arrays and slices](docs/arrays.md) · [Four benchmark suites](benchmarks/README.md)
