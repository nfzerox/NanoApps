"""Replay a hidden desktop app followed by a fresh Home icon tap.

Use the packaged resident. Model Silver's exit and visibility notifications,
then stop at the catalog or Music timer boundary, before loading any app.
"""
from pathlib import Path
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0 as R0, UC_ARM_REG_R1 as R1,
                               UC_ARM_REG_PC as PC, UC_ARM_REG_LR as LR, UC_ARM_REG_SP as SP)
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tools'))
from arm_elf import symbols
from test_untether import load_hrl
from wrap_resident_slot import validate_slot

BASE, HOME, VIEW, MSG, STOP, PREPARE = (0x100000, 0x200000, 0x201000, 0x202000, 0x203000, 0x204000)


def replay(data, offsets, case):
    cpu = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    cpu.mem_map(BASE, 0x200000)
    load_hrl(cpu, data, BASE)
    cpu.reg_write(SP, BASE + 0x200000)
    def write(addr, value):
        cpu.mem_write(addr, struct.pack('<I', value))
    def read(addr):
        return int.from_bytes(cpu.mem_read(addr, 4), 'little')
    def addr(name):
        return BASE + offsets[name]
    def deliver(name, receiver, arg):
        cpu.reg_write(R0, receiver)
        cpu.reg_write(R1, arg)
        cpu.reg_write(LR, STOP | 1)
        try:
            cpu.emu_start(addr(name) | 1, STOP, count=20000)
        except Exception as exc:
            raise AssertionError((case, name, events, hex(cpu.reg_read(PC) - BASE))) from exc
        assert cpu.reg_read(PC) == STOP

    events = []
    event = b'sbitem.SBMusic.clicked' if case == 'music' else b'sbitem.hb.demo.clicked'
    busy = case == 'audio'
    def service(uc, pc, size, name):
        result = 0
        if name == 'hb_silver_rawmsg':
            cpu.mem_write(read(cpu.reg_read(SP)), event + b'\0')
            result = 2 if event.endswith(b'demo.clicked') else 1
        elif name == 'hb_trace_log':
            events.append(bytes(cpu.mem_read(cpu.reg_read(R0), 8)).strip().decode('ascii'))
        elif name in ('hb_fs_is_dir', 'hb_host_screens_ready'):
            result = 1
        elif name == 'hb_app_catalog_load':
            events.append('scan')
        elif name == 'prepare':
            events.append('prepare')
            result = int(not busy)
        cpu.reg_write(R0, result)
        cpu.reg_write(PC, cpu.reg_read(LR))
    for name in ('hb_silver_rawmsg', 'hb_trace_log', 'hb_nav_backswipe_set',
                 'hb_fs_is_dir', 'hb_host_screens_ready', 'hb_app_catalog_load',
                 'hb_time_uptime_us', 'hb_silver_timer_open', 'hb_silver_timer_arm',
                 'hb_silver_timer_stop', 'hb_silver_timer_close', 'prepare'):
        pc = PREPARE if name == 'prepare' else addr(name)
        cpu.hook_add(UC_HOOK_CODE, service, name, begin=pc, end=pc)

    app = addr('s_cur_app_id')
    cpu.mem_write(addr('s_apps_loaded'), b'\x01')
    write(app, 7)
    write(addr('hb_shared'), addr('s_shared'))
    write(addr('s_surface_view'), VIEW)
    write(addr('s_shared') + 24, 0x210000)  # ABI 2 auxiliary block
    if busy:
        write(addr('s_shared') + 36, PREPARE | 1)  # ABI 2 prepare_unload
    for _ in range(2):
        deliver('hb_exit_hook', VIEW, 8)
    assert read(app) == 7
    if case != 'visible':
        deliver('hb_visibility_hook', VIEW + (4 if case == 'other' else 0), 0)
    if case == 'back':
        deliver('hb_visibility_hook', VIEW, 1)
    if case == 'unrelated':
        event = b'sbitem.hb.demo.pressed'
    assert read(app) == 7
    deliver('rawmsg_hook', HOME, MSG)
    if case in ('visible', 'back', 'other', 'unrelated'):
        assert read(app) == 7 and 'COVHOME' not in events and 'scan' not in events
        return
    if busy:
        assert read(addr('s_shared') + 24) == 0x210000
        assert read(app) == 7 and events.count('prepare') == 1 and 'scan' not in events
        busy = False
        deliver('rawmsg_hook', HOME, MSG)
        assert events.count('prepare') == 2
    expected = 'CFWATCH' if case == 'music' else 'scan'
    assert not read(app) and events[-2:] == ['COVHOME', expected], (case, events, read(app))
    assert events.count('COVHOME') == 1
    assert read(addr('s_shared') + 24) == 0
    assert read(addr('s_pending_free_aux')) == 0x210000
    deliver('rawmsg_hook', HOME, MSG)
    assert events.count('COVHOME') == 1


def check(build):
    data, _ = validate_slot((build / 'resident.hbapp').read_bytes())
    offsets = symbols(build / 'silver_resident.reloc.elf')
    for case in ('files', 'music', 'visible', 'other', 'back', 'unrelated', 'audio'):
        replay(data, offsets, case)
    print("PASS: hidden app to Home, Music and catalog entry, resume and audio deferral")


if __name__ == '__main__':
    check(Path(sys.argv[1]))
