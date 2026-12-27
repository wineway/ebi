"""Untimed input and view controls for the Linux x86-64 benchmark ABI."""

import ctypes as c


def _unsigned(value, bits):
    if type(value) is not int or not 0 <= value < (1 << bits):
        raise ValueError(f"expected a u{bits}")
    return value


def checked_order(record_type, fields):
    # A C structure has neither a tag nor a dynamic arity. Check both before
    # conversion and reject out-of-range fields before ctypes can truncate them.
    widths = (64, 64, 32, 16, 8)
    if len(fields) != len(widths) + 1 or fields[0] != "order":
        raise ValueError("expected an order with five fields")
    return record_type(*(_unsigned(x, bits) for x, bits in zip(fields[1:], widths, strict=True)))


def _sum(native, window):
    if len(window) % 4:
        raise ValueError("incomplete u32 element")
    count = len(window) // 4
    words = (c.c_uint32 * count).from_buffer(window)
    out = c.c_uint64()
    assert native.sum(c.byref(out), words, count) == 0
    return out.value


def _parse(native, view_type, window, cap):
    cap = _unsigned(cap, 64)
    source = (c.c_uint8 * len(window)).from_buffer(window)
    view = view_type()
    assert native.parse(c.byref(view), source, len(window), cap) == 0
    assert view.data == c.addressof(source) + 2 and view.length <= len(window) - 2
    return c.string_at(view.data, view.length)


def _reject(function, *args):
    try:
        function(*args)
    except ValueError:
        return
    raise AssertionError(f"accepted invalid input to {function.__name__}")


def check_boundaries(native, order_type, view_type):
    valid = ("order", 0, 1, 1, 0, 0)
    _reject(checked_order, order_type, ("wrong", *valid[1:]))
    _reject(checked_order, order_type, valid[:-1])
    for i, limit in enumerate((1 << 64, 1 << 64, 1 << 32, 1 << 16, 1 << 8), 1):
        _reject(checked_order, order_type, (*valid[:i], limit, *valid[i + 1:]))
    _reject(checked_order, order_type, (*valid[:-1], -1))
    _reject(_sum, native, bytearray([1, 2, 3]))
    _reject(_parse, native, view_type, bytearray(), -1)

    # Pass strict subranges of live backing allocations to the actual objects.
    words = bytearray(4) + b"\xff" * 8 + bytearray(4)
    assert _sum(native, memoryview(words)[4:12]) == 8589934590
    frame = bytearray([9, 0, 3, 30, 20, 10, 0, 9])
    assert _parse(native, view_type, memoryview(frame)[1:7], 3) == bytes([30, 20, 10])

    # Length rejection precedes interpretation of the second slice's bits.
    one = c.c_uint32(1)
    infinity = c.c_uint32(0x7F800000)
    for count, expected in ((0, "length"), (1, "nonfinite")):
        result = c.c_uint32(0xDEADBEEF)
        status = native.dot(c.byref(result), c.byref(one), count, c.byref(infinity), 1)
        assert native.status[status] == expected and result.value == 0xDEADBEEF
