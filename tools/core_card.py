#!/usr/bin/env python3
"""The window of a kernel (--emit=core --shape --gpu=nvptx64) on an NVIDIA card, bit for bit beside the host's `window`.

    tools/core_card.py LIBRARY.so MODEL KERNEL KERNEL.shape KERNEL.ptx [--windows 20] [--seed 1] [--driver libcuda.so.1]

The library has the model and the kernel for the host; the PTX is the image, compiled. Random windows as tools/core_kernel.py
makes them, all arrays in the card's memory. With --time: 2^18 instances, one step; ns an element of the launch alone."""
import argparse
import ctypes as C
import os
import random
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from core_kernel import Pair, Window, read_shape  # noqa: E402
from core_compare import F64  # noqa: E402

GROUP = 128


class Card:
    def __init__(self, driver, ptx, entry):
        self.lib = C.CDLL(driver)
        self.call("cuInit", 0)
        device, self.context, module, self.entry = C.c_int(), C.c_void_p(), C.c_void_p(), C.c_void_p()
        self.call("cuDeviceGet", C.byref(device), 0)
        self.call("cuCtxCreate_v2", C.byref(self.context), 0, device)
        log = C.create_string_buffer(8192)
        options, values = (C.c_int * 2)(5, 6), (C.c_void_p * 2)(C.cast(log, C.c_void_p), 8192)  # the error log and its size
        status = self.lib.cuModuleLoadDataEx(C.byref(module), C.c_char_p(ptx), 2, options, values)
        if status:
            sys.exit(f"the driver takes no such PTX ({status}): {log.value.decode()}")
        self.call("cuModuleGetFunction", C.byref(self.entry), module, entry.encode())

    def call(self, name, *args):
        status = getattr(self.lib, name)(*args)
        if status:
            sys.exit(f"{name}: error {status}")

    def give(self, array):
        at = C.c_uint64()
        self.call("cuMemAlloc_v2", C.byref(at), C.c_size_t(C.sizeof(array)))
        self.call("cuMemcpyHtoD_v2", at, array, C.c_size_t(C.sizeof(array)))
        return at

    def take(self, at, array):
        self.call("cuMemcpyDtoH_v2", array, at, C.c_size_t(C.sizeof(array)))
        self.call("cuMemFree_v2", at)

    def launch(self, args, elements):
        parameters = (C.c_void_p * 1)(C.cast(C.byref(args), C.c_void_p))
        self.call("cuLaunchKernel", self.entry, (elements + GROUP - 1) // GROUP, 1, 1, GROUP, 1, 1, 0, None, parameters, None)
        self.call("cuCtxSynchronize")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("library"), ap.add_argument("model"), ap.add_argument("kernel"), ap.add_argument("shape"), ap.add_argument("ptx")
    ap.add_argument("--windows", type=int, default=20), ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--driver", default="libcuda.so.1"), ap.add_argument("--time", action="store_true")
    a = ap.parse_args()
    pair = Pair(a.library, a.model, a.kernel, random.Random(a.seed), 1.2)
    k, cards = pair.kernel, read_shape(a.shape)
    card = Card(a.driver, open(a.ptx, "rb").read() + b"\0", a.kernel + "_window")
    host = k.entry("window")
    host.restype = None
    different = compared = 0
    for number in range(a.windows):
        if pair.finish(*cards[number % len(cards)]) or not k.entry("admit")(pair.card, pair.table):
            sys.exit(f"{a.kernel}: the shape's own card is refused")
        given, numbers, _ = pair.window(expect=False, **(dict(instances=1 << 18, lanes=1, live=1, slots=2) if a.time else {}))
        arrays = {name: (pair.KINDS.get(name, F64) * len(v))(*v) for name, v in given.items()}
        there = {name: card.give(v) for name, v in arrays.items()}
        elements = numbers["instances"] * numbers["lanes"]
        args = Window(**{name: C.cast(C.c_void_p(at.value), dict(Window._fields_)[name]) for name, at in there.items()}, **numbers)
        if a.time:
            best = min(timed(card, args, elements) for _ in range(100))
            print(f"{a.kernel}: {best / elements * 1e9:.2f} ns an element, {elements} of them")
            return 0
        card.launch(args, elements)
        args = Window(**{name: C.cast(v, dict(Window._fields_)[name]) for name, v in arrays.items()}, **numbers)
        for element in range(elements):
            host(C.byref(args), C.c_size_t(element))
        for name, v in arrays.items():
            back = type(v)()
            card.take(there[name], back)
            compared += len(v)
            if bytes(back) != bytes(v):
                bad = [i for i, (p, q) in enumerate(zip(back, v)) if struct.pack("d", p) != struct.pack("d", q) and not (p != p and q != q)]
                different += len(bad)
                if bad:
                    print(f"  window {number}, `{name}` {bad[0]}: {back[bad[0]]!r} on the card, {v[bad[0]]!r} on the host")
    print(f"{a.kernel}: {a.windows} windows, {compared} numbers: {different} differ")
    return 1 if different else 0


def timed(card, args, elements):
    began = time.perf_counter()
    card.launch(args, elements)
    return time.perf_counter() - began


if __name__ == "__main__":
    sys.exit(main())
