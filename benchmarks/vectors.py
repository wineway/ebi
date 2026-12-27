"""Pinned review vectors and an integer-only binary32 oracle."""

from typing import NamedTuple

SEED = 0xEB115
SIGN = 1 << 31
MAG = SIGN - 1
INF = 0x7F800000
MAX = INF - 1
ONE = 0x3F800000
TWO = 0x40000000
HALF = 0x3F000000
U32 = 2**32 - 1
U64 = 2**64 - 1


class Work(NamedTuple):
    """Logical operations in the separate validation run."""

    checked_floats: int = 0
    multiplies: int = 0
    additions: int = 0
    header_bytes: int = 0


class Case(NamedTuple):
    name: str
    line: str
    expected: str
    work: Work

    @property
    def op(self):
        return self.line.partition(" ")[0]

    def denominator(self):
        # Empty inputs and unsuccessful dot products are priced per call.
        if self.op in ("sum", "dot"):
            n = int(self.line.split(" ", 2)[1])
            if n and self.expected.isdecimal():
                return ("element" if self.op == "sum" else "pair"), n
            return "call", 1
        if self.op == "batch":
            return "order", self.work.multiplies
        return {"order": "order", "layout": "query", "parse": "frame"}[self.op], 1


def integer(bits):
    """Convert a finite binary32 to an exact signed multiple of 2**-149."""
    exponent, mantissa = divmod(bits & MAG, 1 << 23)
    if exponent == 255:
        raise ValueError("nonfinite")
    if exponent:
        mantissa = (mantissa + (1 << 23)) << (exponent - 1)
    return -mantissa if bits & SIGN else mantissa


def pack(value, scale, negative_zero=False):
    """Round value * 2**-scale to binary32, nearest with ties to even."""
    sign = SIGN if value < 0 or (value == 0 and negative_zero) else 0
    n = abs(value)
    shift = max(scale - 149, n.bit_length() - 24)
    unit = 1 << shift
    q, r = divmod(n, unit)
    if 2 * r > unit or (2 * r == unit and q & 1):
        q += 1
    if not q:
        return sign
    exponent = q.bit_length() - 1 + shift - scale
    if exponent > 127:
        raise OverflowError
    if exponent < -126:
        return sign | q
    # Rounding up may have produced a 25th bit.
    mantissa = (q >> (q.bit_length() - 24)) & 0x7FFFFF
    return sign | ((exponent + 127) << 23) | mantissa


def dot(a, b):
    if len(a) != len(b):
        return "length", Work()
    for i, x in enumerate(a + b, 1):
        if (x & MAG) >= INF:
            return "nonfinite", Work(checked_floats=i)
    checked = len(a) + len(b)
    acc = 0
    for i, (x, y) in enumerate(zip(a, b)):
        try:
            p = pack(integer(x) * integer(y), 298, (x ^ y) & SIGN)
        except OverflowError:
            return "badarith", Work(checked, i + 1, i)
        try:
            acc = pack(integer(acc) + integer(p), 149, p == acc == SIGN)
        except OverflowError:
            return "badarith", Work(checked, i + 1, i + 1)
    return str(acc), Work(checked, len(a), len(a))


def row(name, op, values, expected, work=Work()):
    return Case(name, " ".join([op, *map(str, values)]), str(expected), work)


def dot_case(name, a, b, want=None):
    actual, work = dot(a, b)
    if want is not None and actual != want:
        raise ValueError(f"oracle {name}: {actual} != {want}")
    return row("dot_" + name, "dot", [len(a), len(b)] + a + b, actual, work)


def generate():
    state = SEED

    def word():
        nonlocal state
        state = (1664525 * state + 1013904223) & U32
        return state

    # Review host's System V x86-64 layout.
    yield row("layout64", "layout", [], "24 8 0 8 16 20 22")
    orders = [
        (0, 0, 0, 0, 0), (1, U64, 0, 1, 1), (2, U64, 1, 1, 1),
        (3, 2**63, 2, 1, 0), (U64, U64, U32, 65535, 255), (4, 1, U32, 0, 255),
    ]
    orders.extend((i, (word() << 32) | word(), word(), word() & 65535, word() & 255)
                  for i in range(32))
    for i, fields in enumerate(orders):
        p = fields[1] * fields[2]
        yield row(f"order_{i}", "order", fields, f"{p >> 64} {p & U64}", Work(multiplies=1))
    for n in (0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 127, 128, 129, 1024, 65536):
        for kind, values in (("max", [U32] * n), ("mixed", [word() for _ in range(n)])):
            if n == 0 and kind == "mixed":
                continue
            yield row(f"sum_{kind}_{n}", "sum", [n] + values, sum(values), Work(additions=n))

    # Fixed answers also check the integer oracle.
    for case in (
        ("empty", [], [], "0"),
        ("mismatch", [ONE], [], "length"),
        ("mismatch_nan", [INF + 1], [], "length"),
        ("inf", [ONE], [INF], "nonfinite"),
        ("nan", [0x7FC00001], [ONE], "nonfinite"),
        ("pre_scan", [MAX, INF], [TWO, ONE], "nonfinite"),
        ("signed_zero", [SIGN], [ONE], "0"),
        ("negative_underflow", [SIGN | 1], [HALF], "0"),
        ("subnormal", [1], [ONE], "1"),
        ("tie_down", [1], [HALF], "0"),
        ("tie_up", [3], [HALF], "2"),
        ("carry", [0x7FFFFF, 1], [ONE, ONE], str(0x800000)),
        ("max", [MAX], [ONE], str(MAX)),
        ("multiply_overflow", [MAX], [TWO], "badarith"),
        ("add_overflow", [MAX, MAX], [ONE, ONE], "badarith"),
        ("fma_round", [SIGN | ONE, ONE + 1], [ONE, ONE - 2], "0"),
        ("fma_overflow", [SIGN | MAX, MAX], [ONE, TWO], "badarith"),
        ("reassociate", [0x4B800000, ONE, 0xCB800000], [ONE, ONE, ONE], "0"),
        ("cancel", [MAX, SIGN | MAX], [ONE, ONE], "0"),
        ("negative", [SIGN | ONE], [ONE], str(SIGN | ONE)),
    ):
        yield dot_case(*case)

    def moderate():
        return (word() & (SIGN | 0x7FFFFF)) | ((96 + ((word() >> 21) & 63)) << 23)

    for n in (3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 257):
        yield dot_case(f"len_{n}", [moderate() for _ in range(n)], [moderate() for _ in range(n)])
    for i in range(256):
        yield dot_case(f"bits_{i}", [word() for _ in range(4)], [word() for _ in range(4)])

    for name, cap, data, status in (
        ("empty", 65535, [], "header"), ("one", 65535, [0], "header"),
        ("zero", 0, [0, 0], "ok 2 0 2 0"), ("zero_tail", 0, [0, 0, 3], "ok 2 0 2 1"),
        ("exact", 1, [0, 1, 7], "ok 2 1 3 0"), ("tail", 1, [0, 1, 7, 9], "ok 2 1 3 1"),
        ("short", 2, [0, 2, 7], "truncated"), ("cap", 1, [0, 2, 7, 8], "limit"),
        ("priority", 1, [0, 2], "limit"), ("max_short", 65535, [255, 255], "truncated"),
        ("endian", 256, [1, 0] + [3] * 256, "ok 2 256 258 0"),
        ("max", 65535, [255, 255] + [42] * 65535, "ok 2 65535 65537 0"),
    ):
        yield row("parse_" + name, "parse", [cap, len(data)] + data, status,
                  Work(header_bytes=2 if len(data) >= 2 else 0))


def order_batch(cases):
    orders = [c.line.split()[1:] for c in cases if c.op == "order"]
    checksum = sum(int(o[1]) * int(o[2]) for o in orders) % (1 << 128)
    values = [len(orders)] + [v for order in orders for v in order]
    return row("order_batch", "batch", values, f"{checksum >> 64} {checksum & U64}",
               Work(multiplies=len(orders), additions=len(orders)))


def check_math():
    bound = U64 // U32
    if not (bound == 4294967297 and bound * U32 == U64 < (bound + 1) * U32):
        raise ValueError("incorrect u32 length bound")
    if U64 * U32 != 79228162495817593515539431425:
        raise ValueError("incorrect order bound")
    if pack(integer(SIGN | 1) * integer(HALF), 298) != SIGN:
        raise ValueError("incorrect sign on underflow")
    for sign in (0, SIGN):
        for exp in range(255):
            for mantissa in (0, 1, 0x3FFFFF, 0x400000, 0x7FFFFE, 0x7FFFFF):
                bits = sign | (exp << 23) | mantissa
                if pack(integer(bits), 149, sign) != bits:
                    raise ValueError(f"binary32 roundtrip failed for {bits:#x}")
    return bound
