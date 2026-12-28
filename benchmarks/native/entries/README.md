# Order entry costs

Run a smoke check from the repository root on Linux x86-64 with Clang 21.1.

```sh
python3 -B benchmarks/native/entries/measure.py \
  --ebi build/native/ebi --cxx clang++-21 --objdump llvm-objdump-21 \
  --output build/order-entries --smoke
```

The smoke check runs two pairs per path in a temporary directory. Omit
`--smoke` and choose an empty output directory to retain a 16-pair run.
Use `--pin N` to override the lowest available logical CPU.

The driver takes [the order kernel](../../ebi/bench_order.ebi), names the
module `order` and requires `native` and `zero_alloc` on `value/1`. It links
one host object separately with the generated Ebi object and the
[Clang control](value.cpp). Both use `-O3`, the same entry symbol, two
pointer checks, a caller-owned `u128` result and a status code. Linked
disassembly verifies the call inside each timed loop.

- **Direct** passes a prevalidated 24-byte order by address.
- **Dynamic** starts with a tag, field count and five signed 128-bit integers.
  Each call checks the pointers, tag, count and every field range, constructs
  a native order and calls the same leaf. The reported time includes conversion.

Each full round supplies 65,536 new orders to all four runs in randomized
paired order. Each run warms up once and times eight sweeps. Input setup,
boundary tests and answer checks occur outside the timer. The host compares
every product and status with Python integer results after each sweep.

`results.json` records CPU and tool details, commands, artifact hashes,
ordering, warmup, call counts and raw sweep times. The `.orders` and
`.answers` files preserve the shared inputs and verified answers in
little-endian Python `struct` formats `<QQIHBx` and `<QQI` (low word, high
word, status). Each path reports medians, median absolute deviations and
paired Ebi/C++ time and throughput ratios. The fourth and thirteenth ordered
time ratios give a median interval with 97.87% nominal coverage under
independent, identically distributed continuous sampling. These local
observations do not establish a release threshold.
