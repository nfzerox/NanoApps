"""Run the packaged page entry and exit against a synthetic one-song album.

The host catalog and navigation fixtures both substitute the query boundary.
Use the actual optimized resident here so a lost factory call cannot pass.
"""
from pathlib import Path
import re
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0 as R0, UC_ARM_REG_R1 as R1,
                               UC_ARM_REG_R2 as R2, UC_ARM_REG_R3 as R3, UC_ARM_REG_SP as SP,
                               UC_ARM_REG_LR as LR, UC_ARM_REG_PC as PC)

CF = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(CF.parents[1] / "tools"))
from arm_elf import symbols
from test_untether import load_hrl
from wrap_resident_slot import validate_slot

BASE, PLAYER, LIB, STRING, STOP = 0x100000, 0x200000, 0x201000, 0x202000, 0x203000


def check(build):
    data, _ = validate_slot((build / "resident.hbapp").read_bytes())
    assert data == (build / "silver_resident.hbapp").read_bytes()
    syms = symbols(build / "silver_resident.reloc.elf")
    api = {k: int(v, 16) for k, v in re.findall(
        r"^#define CF_(\w+)\s+(0x[0-9a-fA-F]+)", (CF / "src/cf_native_api.h").read_text(), re.M)}
    # GCC's -mword-relocations emits direct Thumb entries and plain
    # addresses for calls that set the Thumb bit later. Check just the
    # packaged image, excluding the header, relocations and slot metadata.
    # This is a retention check. The behavioral test below still matters.
    size, = struct.unpack_from("<I", data, 8)
    words = {w & ~1 for w, in struct.iter_unpack("<I", data[24:24 + (size & ~3)])}
    services = {k: v for k, v in api.items() if k.startswith("ADDR_")}
    missing = sorted(k for k, v in services.items() if v not in words)
    assert services and not missing, ("missing service literals", missing)
    print(f"PASS: {len(services)} Music, GL text and file service literals in packaged image")
    cpu = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    cpu.mem_map(BASE, 0x400000)
    cpu.mem_map(0x08000000, 0x600000)
    load_hrl(cpu, data, BASE)
    cpu.mem_write(STRING, b"Album\0")

    def write(addr, *words):
        cpu.mem_write(addr, struct.pack(f"<{len(words)}I", *words))

    calls = []
    live = set()
    heap = 0x300000
    callbacks = {addr: name[5:] for name, addr in api.items() if name.startswith("ADDR_")}
    for name in ("hb_os_alloc", "hb_os_free", "hb_fs_size", "hb_fs_is_dir", "hb_time_uptime_us"):
        callbacks[BASE + syms[name]] = name
    for obj, prefix in ((PLAYER, "MP_VT_"), (LIB, "LIB_VT_")):
        write(obj, obj + 0x400)
        for name, offset in api.items():
            if name.startswith(prefix):
                addr = 0x210000 + len(callbacks) * 8
                callbacks[addr] = name[len(prefix):]
                write(obj + 0x400 + offset, addr + 1)

    def service(uc, addr, size, name):
        nonlocal heap
        a, b, c = (uc.reg_read(r) for r in (R0, R1, R2))
        result = 0
        if name == "hb_os_alloc":
            result = heap
            live.add(heap)
            heap += (a + 15) & ~15
            assert heap < 0x480000
        elif name == "hb_os_free":
            live.remove(a)
        elif name == "hb_fs_is_dir":
            result = 1
        elif name == "MP_GET":
            result = 0 if case == "no player" else PLAYER
        elif name == "LIB_FOR_MODE":
            assert a == 3
            calls.append(name)
            result = 0 if case == "no model" else LIB
        elif name in ("CLEAR_PRIVATE", "MEDIA_MASK", "DTOR_DEL"):
            assert a == LIB
            if name == "MEDIA_MASK":
                assert (b, c) == (1, 0)
            calls.append(name)
        elif name == "FILTER_CTOR":
            write(a, 0, 0, 0)
        elif name in ("ALBUM_COUNT", "TRACK_COUNT"):
            assert a == LIB
            result = 1
        elif name == "GET_ALBUM":
            assert (b, c) == (LIB, 0)
            write(a, 0, 0, 7)
        elif name == "LIB_GET_TRACK":
            assert (b, c) == (LIB, 0)
            write(a, 1)
        elif name == "TRACK_GET_PID":
            result = 42
            uc.reg_write(R1, 0)
        elif name == "TSTRING_CSTR":
            result = STRING
        elif name not in ("hb_fs_size", "hb_time_uptime_us", "GET_CUR_TRACK", "SET_ALBUM",
                          "TRACK_GET_ARTID", "TRACK_GET_ALBUM", "TRACK_GET_ART", "TRACK_GET_TITLE",
                          "TRACK_DTOR", "TRACK_CTOR", "FILTER_DTOR"):
            raise AssertionError(name)
        uc.reg_write(R0, result)
        uc.reg_write(PC, uc.reg_read(LR))

    for addr, name in callbacks.items():
        cpu.hook_add(UC_HOOK_CODE, service, name, begin=addr, end=addr)

    def run(name):
        cpu.reg_write(SP, 0x4ff000)
        cpu.reg_write(LR, STOP + 1)
        cpu.emu_start(BASE + syms[name] + 1, STOP, count=3000000)
        assert cpu.reg_read(PC) == STOP, name
        return cpu.reg_read(R0)

    # Exercise the real retired-page draw after the catalog has been released.
    # Simulate GL state only. The device compositor determines what is visible.
    def check_preview():
        scissor = True
        color = None
        clears = []

        def gl(uc, addr, size, name):
            nonlocal scissor, color
            if name == "glDisable":
                assert uc.reg_read(R0) == 0x0C11  # GL_SCISSOR_TEST
                scissor = False
            elif name == "glClearColor":
                color = tuple(uc.reg_read(r) for r in (R0, R1, R2, R3))
            elif name == "glClear":
                assert uc.reg_read(R0) == 0x4000  # GL_COLOR_BUFFER_BIT
                clears.append((scissor, color))
            uc.reg_write(PC, uc.reg_read(LR))

        for name in ("glDisable", "glClearColor", "glClear"):
            addr = BASE + syms[name]
            cpu.hook_add(UC_HOOK_CODE, gl, name, begin=addr, end=addr)
        calls.clear()
        for _ in range(2):
            clears.clear()
            run("cf_page_clear_idle")
            assert clears == [(False, (0, 0, 0, 0))], clears
            assert color == (0, 0, 0, 0x3F800000)  # opaque black for subsequent draws
            assert not calls and not live
        print("PASS: retired previews clear the full canvas transparently after exit")

    query = ["LIB_FOR_MODE", "CLEAR_PRIVATE", "MEDIA_MASK", "DTOR_DEL"]
    for case in ("no player", "no context", "ready", "no model", "ready"):
        calls.clear()
        write(PLAYER + api["MP_OFF_DBCTX"], 0 if case == "no context" else STRING)
        ok = run("cf_page_begin")
        assert ok == int(case == "ready"), (case, ok, calls)
        if ok:
            # One query for the index and one for the live digest.
            assert calls == query * 2, calls
            run("cf_page_end")
        else:
            assert calls == (["LIB_FOR_MODE"] if case == "no model" else []), (case, calls)
        assert not live, (case, live)
    check_preview()
    print("PASS: packed Music page entry, private album scan, digest, failures and re-entry")


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Assertions must be enabled")
    check(Path(sys.argv[1]))
