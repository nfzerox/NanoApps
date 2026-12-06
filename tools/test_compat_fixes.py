"""Execute the resident's RAM fixes (Bluetooth, A1717 dock, EarPods) and SDK glAlphaFunc."""
from pathlib import Path
import struct
import unittest
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_INTR, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2,
    UC_ARM_REG_R12, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_SP)
from arm_elf import symbols
from test_untether import load_hrl

ROOT = Path(__file__).resolve().parents[1]
BT, DOCK, PORT = 0x082b2bd6, 0x084df4c4, 0x08918558
ACC_PROD_CMP = 0x08025392
STOP, PACKET = 0x09f00000, 0x09e00000
BT_STOCK = bytes.fromhex('01ee10ca91ed010ab8ee400bb8ee411b08ee010bbceec00b81ed010a')
DOCK_STOCK = bytes.fromhex('10b54178022909d1811c05481a224ef706e9bde81040034848f7c0ba10bd0000a077ae08d4879108')
EARPODS_SITES = {
    0x083db320: bytes.fromhex('38b58df800008df80110'),
    0x083ae17c: bytes.fromhex('2de9f0410c008cb016461d46'),
    0x0854fb1c: bytes.fromhex('054810b5002490f8b100'),
    0x08550274: bytes.fromhex('10b50024022801d30120'),
    0x0812c108: bytes.fromhex('1cb50020009001908df80100'),
    0x08195afc: bytes.fromhex('38b5054669464ff4a460'),
    0x081e47a8: bytes.fromhex('2de9f047044600200229'),
    0x0802538e: bytes.fromhex('01280fd002280dd0'),
}
CODEC_EN_SLOT, CODEC_EN_STOCK = 0x0890c3dc, 0x080d0409
MP_PAUSE_SLOT, MP_PAUSE_STOCK = 0x087a1af0 + 0x110, 0x08261235


class Machine:
    def __init__(self, base=0x09a00000):
        prefix = ROOT / 'system/silver_resident/build/silver_resident'
        self.syms = symbols(prefix.with_suffix('.reloc.elf'))
        self.base = base
        self.m = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        self.m.mem_map(0x08000000, 0x02000000)
        load_hrl(self.m, prefix.with_suffix('.hbapp').read_bytes(), base)
        self.m.mem_write(BT, BT_STOCK)
        self.m.mem_write(DOCK, DOCK_STOCK)
        self.flushes, self.irqs, self.calls = [], [], []
        self.files = set()
        self.ready_after_sleep = False
        self.sleep_state = None
        self.m.hook_add(UC_HOOK_INTR, self.on_svc)
        self.m.hook_add(UC_HOOK_CODE, self.service)

    def on_svc(self, m, n, _):
        sel = m.reg_read(UC_ARM_REG_R12)
        if sel == 7:
            self.flushes.append((m.reg_read(UC_ARM_REG_R0), m.reg_read(UC_ARM_REG_R1)))
        elif sel == 0:
            self.irqs.append(('disable',))
            m.reg_write(UC_ARM_REG_R0, 0x1234)
        elif sel == 1:
            self.irqs.append(('restore', m.reg_read(UC_ARM_REG_R0)))

    def service(self, m, addr, size, _):
        r0, r1, r2 = [m.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2)]
        if addr == 0x0842d6e0:
            m.mem_write(r0, bytes(m.mem_read(r1, r2)))
            self.calls.append(('copy', r2))
        elif addr == 0x08427a60:
            self.calls.append(('notify', r0))
            r0 = 0xace
        elif addr == 0x0842a994:
            r0 = 0x088ee000
        elif addr == 0x0802fbd8:
            self.calls.append(('post', r0, r1))
            r0 = 0
        elif addr == 0x080d0408:
            self.calls.append(('power', r0, r1))
            r0 = 0
        elif addr == 0x0841bfb4:
            r0 = 0x088f0000
        elif addr == 0x0824dd12:
            self.calls.append(('route', r0, r1, r2))
            r0 = 0
        elif addr == 0x0842b1dc:
            self.calls.append(('sleep', r0, r1))
            if self.sleep_state is not None:
                m.mem_write(PORT, self.sleep_state)
            elif self.ready_after_sleep:
                m.mem_write(PORT, b'\x03')
            r0 = 0
        elif addr == (self.address('hb_fs_exists') & ~1):
            path = bytes(m.mem_read(r0, 64)).split(b'\0', 1)[0].decode()
            r0 = 1 if path in self.files else 0
        elif addr == (self.address('hb_os_alloc') & ~1):
            self.calls.append(('alloc', r0))
            r0 = 0  # skip allocating 1 MB sled inside unit test
        elif addr == 0x083d4e28:
            self.calls.append(('task_alloc',))
            r0 = 0x09d00000
        elif addr == 0x083d3cc4:
            self.calls.append(('task_name', bytes(m.mem_read(r1, 32)).split(b'\0', 1)[0].decode()))
            r0 = 0
        elif addr == 0x083d26cc:
            self.calls.append(('task_init', r0))
            r0 = 0
        elif addr == 0x083d2700:
            self.calls.append(('task_start', r0))
            r0 = 0
        else:
            return
        m.reg_write(UC_ARM_REG_R0, r0)
        m.reg_write(UC_ARM_REG_PC, m.reg_read(UC_ARM_REG_LR))

    def seed_earpods_stock(self):
        for addr, data in EARPODS_SITES.items():
            self.m.mem_write(addr, data)
        self.m.mem_write(CODEC_EN_SLOT, struct.pack('<I', CODEC_EN_STOCK))
        self.m.mem_write(MP_PAUSE_SLOT, struct.pack('<I', MP_PAUSE_STOCK))

    def address(self, name):
        return self.base + (self.syms[name] & ~1)

    def call(self, fn, arg=0):
        address = self.address(fn) if isinstance(fn, str) else fn
        self.m.reg_write(UC_ARM_REG_R0, arg)
        self.m.reg_write(UC_ARM_REG_SP, 0x09f80000)
        self.m.reg_write(UC_ARM_REG_LR, STOP | 1)
        self.m.emu_start(address | 1, STOP, count=100000)
        assert self.m.reg_read(UC_ARM_REG_PC) == STOP
        return self.m.reg_read(UC_ARM_REG_R0)

    def packet(self, vendor=0x05ac, kind=5, packet_type=2):
        b = bytearray(28)
        b[1] = packet_type
        b[15:17] = vendor.to_bytes(2, 'big')
        b[18:20] = kind.to_bytes(2, 'big')
        self.m.mem_write(PACKET, bytes(b))
        return b


class CompatTests(unittest.TestCase):
    def test_bluetooth_guard_idempotence_and_timestamp_arithmetic(self):
        x = Machine()
        x.m.mem_write(BT, b'\0')
        self.assertEqual(x.call('hb_bluetooth_fix'), 0)
        self.assertFalse(x.flushes)
        self.assertFalse(x.irqs)
        x.m.mem_write(BT, BT_STOCK)
        self.assertEqual(x.call('hb_bluetooth_fix'), 1)
        self.assertEqual(x.flushes, [(BT & ~31, 64)])
        self.assertEqual(x.irqs, [('disable',), ('restore', 0x1234)])
        self.assertEqual(x.call('hb_bluetooth_fix'), 2)
        self.assertEqual(len(x.flushes), 1)
        for stamp, frames in ((123, 1), (0xfffffff0, 10), (0, 0x12345)):
            x.m.mem_write(PACKET + 4, struct.pack('<I', stamp))
            x.m.reg_write(UC_ARM_REG_R1, PACKET)
            x.m.reg_write(UC_ARM_REG_R12, frames)
            x.m.emu_start(BT | 1, BT + 28, count=100)
            self.assertEqual(struct.unpack('<I', x.m.mem_read(PACKET + 4, 4))[0],
                             (stamp + frames * 128) & 0xffffffff)

    def test_dock_mismatch_never_writes(self):
        x = Machine()
        x.m.mem_write(DOCK + 36, b'\0')  # literal pool is checked too
        before = bytes(x.m.mem_read(DOCK, 40))
        self.assertEqual(x.call('hb_dock_fix'), 0)
        self.assertEqual(bytes(x.m.mem_read(DOCK, 40)), before)
        self.assertFalse(x.flushes)

    def test_dock_hook_preserves_other_accessories_at_near_and_far_heap_addresses(self):
        for base in (0x08800000, 0x09a00000):
            with self.subTest(base=hex(base)):
                x = Machine(base)
                self.assertEqual(x.call('hb_dock_fix'), 1)
                self.assertEqual(x.call('hb_dock_fix'), 2)
                self.assertEqual(bytes(x.m.mem_read(DOCK + 10, 30)), DOCK_STOCK[10:])
                packet = x.packet(vendor=0x1234)
                self.assertEqual(x.call(DOCK, PACKET), 0xace)
                self.assertEqual(bytes(x.m.mem_read(0x08ae77a0, 26)), bytes(packet[2:]))
                self.assertFalse(any(c[0] == 'post' for c in x.calls))
                x.calls.clear()
                packet = x.packet(packet_type=1)
                self.assertEqual(x.call(DOCK, PACKET), PACKET)
                self.assertFalse(x.calls)

    def test_dock_only_powers_matching_ready_accessory(self):
        x = Machine()
        x.call('hb_dock_fix')
        packet = x.packet()
        x.call(DOCK, PACKET)
        packet[19] = 2
        self.assertEqual(bytes(x.m.mem_read(0x08ae77a0, 26)), bytes(packet[2:]))
        self.assertEqual(len([c for c in x.calls if c[0] == 'post']), 1)
        power_callback = [c[2] for c in x.calls if c[0] == 'post'][0]
        x.m.mem_write(PORT, b'\x00')
        x.ready_after_sleep = True
        # A non-ID packet (packet_type != 2) must not clear dock_seen while waiting.
        x.packet(vendor=0x1234, packet_type=1)
        x.call(DOCK, PACKET)
        x.call(power_callback)
        self.assertIn(('route', 0x088f0000, 1, 0), x.calls)
        self.assertIn(('power', 4, 1), x.calls)
        # Detaching restores 3.5 mm route (0) and disables MikeyBus power if still >= 4.
        x.calls.clear()
        x.m.mem_write(PORT, b'\x04')
        x.call('hb_dock_on_detach')
        self.assertEqual(x.calls, [('route', 0x088f0000, 0, 0), ('power', 4, 0)])
        # Second detach is a no-op.
        x.calls.clear()
        x.call('hb_dock_on_detach')
        self.assertFalse(x.calls)
        # Re-dock and test UI poll detach fallback when PORT_STATE drops to 0.
        x.packet()
        x.call(DOCK, PACKET)
        x.m.mem_write(PORT, b'\x03')
        x.m.mem_write(0x08a944cc + 0xb1, b'\x01')
        x.call(power_callback)
        x.calls.clear()
        x.m.mem_write(PORT, b'\x04')
        x.call('hb_dock_ui_poll')
        self.assertFalse(x.calls)  # still attached
        x.m.mem_write(PORT, b'\x00')
        x.call('hb_dock_ui_poll')
        self.assertEqual(x.calls, [('route', 0x088f0000, 0, 0)])
        # Re-arm dock_seen for remaining state/timeout checks.
        x.packet()
        x.call(DOCK, PACKET)
        for state in (0, 1, 4):
            x.calls.clear()
            x.ready_after_sleep = False
            x.m.mem_write(PORT, bytes([state]))
            x.call(power_callback)
            self.assertFalse(any(c[0] == 'power' for c in x.calls))
        # Detaching after becoming active (1 -> 0) aborts immediately without 40 sleeps.
        x.calls.clear()
        x.m.mem_write(PORT, b'\x01')
        x.sleep_state = b'\x00'
        x.call(power_callback)
        self.assertFalse(any(c[0] == 'power' for c in x.calls))
        self.assertEqual(len([c for c in x.calls if c[0] == 'sleep']), 1)
        x.sleep_state = None
        x.packet(vendor=0x1234)
        x.call(DOCK, PACKET)
        x.calls.clear()
        x.m.mem_write(PORT, b'\x03')
        x.call(power_callback)
        self.assertFalse(x.calls)

    def test_earpods_guard_opt_out_and_coexistence_with_dock(self):
        # Stock mismatch leaves firmware untouched.
        x = Machine()
        self.assertEqual(x.call('hb_earpods_fix'), 0)
        self.assertFalse(x.flushes)

        # Opt-out file skips without patching.
        for opt_out in ('/Data/earpods.off', '/Apps/Data/earpods.off'):
            x = Machine()
            x.seed_earpods_stock()
            x.files.add(opt_out)
            self.assertEqual(x.call('hb_earpods_fix'), 0)
            self.assertEqual(bytes(x.m.mem_read(ACC_PROD_CMP, 2)), b'\x02\x28')

        # Default install: both dock_fix and earpods_fix active together.
        x = Machine()
        x.seed_earpods_stock()
        self.assertEqual(x.call('hb_dock_fix'), 1)
        self.assertEqual(x.call('hb_earpods_fix'), 1)
        self.assertEqual(x.call('hb_earpods_fix'), 2)
        self.assertEqual(bytes(x.m.mem_read(ACC_PROD_CMP, 2)), b'\xe1\x28')
        self.assertIn(('task_name', 'EarPodsTask'), x.calls)
        self.assertIn(('task_start', 0x09d00000), x.calls)
        self.assertEqual(x.irqs, [('disable',), ('restore', 0x1234)])
        self.assertNotEqual(struct.unpack('<I', x.m.mem_read(CODEC_EN_SLOT, 4))[0], CODEC_EN_STOCK)
        self.assertNotEqual(struct.unpack('<I', x.m.mem_read(MP_PAUSE_SLOT, 4))[0], MP_PAUSE_STOCK)

        # With EarPods active (cmp r0,#0xe1), A1717 (5) and product 2 map to 1;
        # EarPods (0xe1) stay 0xe1 so acc_is_earpods() and cmp r0,#0xe1 both match.
        x.calls.clear()
        pkt = x.packet(kind=5)
        x.call(DOCK, PACKET)
        pkt[19] = 1
        self.assertEqual(bytes(x.m.mem_read(0x08ae77a0, 26)), bytes(pkt[2:]))
        self.assertEqual(len([c for c in x.calls if c[0] == 'post']), 1)

        x.calls.clear()
        pkt = x.packet(kind=2)
        x.call(DOCK, PACKET)
        pkt[19] = 1
        self.assertEqual(bytes(x.m.mem_read(0x08ae77a0, 26)), bytes(pkt[2:]))
        self.assertFalse(any(c[0] == 'post' for c in x.calls))

        x.calls.clear()
        pkt = x.packet(kind=0xe1)
        x.call(DOCK, PACKET)
        self.assertEqual(bytes(x.m.mem_read(0x08ae77a0, 26)), bytes(pkt[2:]))
        self.assertFalse(any(c[0] == 'post' for c in x.calls))


class GlAlphaFuncTests(unittest.TestCase):
    def test_gl_alpha_func_writes_real_gl_state(self):
        import subprocess
        import tempfile
        base = 0x09a00000
        state, dispatch_gc = 0x09c00000, 0x09c10000
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / 'gl.elf'
            bin_path = Path(td) / 'gl.bin'
            subprocess.run([
                'arm-none-eabi-gcc', '-mcpu=cortex-a8', '-mthumb', '-mfloat-abi=soft',
                '-mfpu=neon', '-fno-pic', '-fno-builtin', '-ffreestanding', '-nostdlib',
                '-Os', '-I', str(ROOT / 'sdk'), '-I', str(ROOT / 'sdk/freestanding'),
                '-Wl,--build-id=none', '-Wl,-e,glAlphaFunc', f'-Wl,-Ttext,{base:#x}',
                str(ROOT / 'sdk/gl.c'), '-lgcc', '-o', str(elf),
            ], check=True)
            subprocess.run(['arm-none-eabi-objcopy', '-O', 'binary', str(elf), str(bin_path)], check=True)
            syms = symbols(elf)
            code = bin_path.read_bytes()

        m = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        m.mem_map(0x08000000, 0x02000000)
        m.mem_write(base, code)
        errors = []

        def on_code(uc, addr, size, _):
            if addr == 0x083c2df0:  # A_OGL_GETTLS
                uc.reg_write(UC_ARM_REG_R0, state)
                uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))
            elif addr == 0x08408ca4:  # A_OGL_SETERR
                errors.append((uc.reg_read(UC_ARM_REG_R0), uc.reg_read(UC_ARM_REG_R1)))
                uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))
            elif addr == 0x0841c1b4:  # A_ENV_GETTLS (must not be used by glAlphaFunc)
                raise AssertionError('glAlphaFunc called A_ENV_GETTLS instead of A_OGL_GETTLS')

        m.hook_add(UC_HOOK_CODE, on_code)
        fn = syms['glAlphaFunc'] & ~1

        def call_alpha(func_enum, ref_float):
            m.reg_write(UC_ARM_REG_R0, func_enum)
            m.reg_write(UC_ARM_REG_R1, struct.unpack('<I', struct.pack('<f', ref_float))[0])
            m.reg_write(UC_ARM_REG_SP, 0x09f80000)
            m.reg_write(UC_ARM_REG_LR, STOP | 1)
            m.emu_start(fn | 1, STOP, count=10000)
            self.assertEqual(m.reg_read(UC_ARM_REG_PC), STOP)

        # GL_GREATER (0x0204), ref 0.5f -> func=4 (bits 31-29), ref=128 (bits 28-21)
        call_alpha(0x0204, 0.5)
        self.assertEqual(struct.unpack('<I', m.mem_read(state + 0x3d0, 4))[0], (4 << 29) | (128 << 21))
        self.assertEqual(struct.unpack('<I', m.mem_read(state + 0x5d4, 4))[0], 1)
        self.assertEqual(bytes(m.mem_read(dispatch_gc, 0x600)), bytes(0x600))

        # Re-setting the same value does not re-dirty.
        m.mem_write(state + 0x5d4, struct.pack('<I', 0))
        call_alpha(0x0204, 0.5)
        self.assertEqual(struct.unpack('<I', m.mem_read(state + 0x5d4, 4))[0], 0)

        # Clamping: ref=1.0f -> 255 (post-clamp), GL_ALWAYS (0x0207) -> func=7.
        call_alpha(0x0207, 1.0)
        self.assertEqual(struct.unpack('<I', m.mem_read(state + 0x3d0, 4))[0], (7 << 29) | (255 << 21))
        self.assertEqual(struct.unpack('<I', m.mem_read(state + 0x5d4, 4))[0], 1)

        # Invalid enum reports GL_INVALID_ENUM against the real state object.
        call_alpha(0x01ff, 0.0)
        self.assertEqual(errors, [(state, 0x500)])


if __name__ == '__main__':
    unittest.main(verbosity=2)
