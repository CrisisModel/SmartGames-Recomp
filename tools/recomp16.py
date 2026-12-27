#!/usr/bin/env python3
"""
Static 16-bit Windows 3.1 NE -> C Recompiler for Smart Games Challenge #1 (SGC1.EXE).
Parses NE segments, walks NE relocation chains, resolves all Win16 API ordinal imports,
performs recursive-descent 16-bit x86 (+386 prefix + x87 FPU) disassembly, and emits
portable C source files compiled natively for 64-bit modern Windows.
"""

import os
import sys
import struct
import hashlib
import argparse
from collections import defaultdict, deque

VERIFIED_SHA256 = {
    'sg1':  '462f835f6c76f93376675f72f63b167119c5a616065c2a6fb0705170db09d11c',
    'sgwp': '622bafef69569358d969b86f11da557a208748aa757f630683b26d8c208a1f4d',
    'sgsj': '93eb58eecbd064386f8952648f404a5ff1e8cae398ea871d39f9361ca26fc358',
}

GAME_META = {
    'sg1':  ('SGC1.EXE',  'SGC1.INI',  'userdata_sg1',  'SmartGames - Puzzle Challenge\\SUPPORT\\OPT'),
    'sgwp': ('SGWP1.EXE', 'SGWP1.INI', 'userdata_sgwp', 'SGWordPuzzles'),
    'sgsj': ('SGSJ.EXE',  'SGSJ.INI',  'userdata_sgsj', 'SGStrataJams\\SUPPORT\\OPT'),
}


def find_file_ci(root_dir, target_name):
    """Case-insensitively find target_name anywhere under root_dir."""
    tlow = target_name.lower()
    for dirpath, _, filenames in os.walk(root_dir):
        for fn in filenames:
            if fn.lower() == tlow:
                return os.path.join(dirpath, fn)
    return None


def extract_sg1_icon(raw, ico_out_path):
    """Extract RT_ICON #1 from SGC1.EXE NE resources into a standalone .ico file."""
    ne_off = struct.unpack_from('<H', raw, 0x3C)[0]
    res_off = ne_off + struct.unpack_from('<H', raw, ne_off + 0x24)[0]
    shift = struct.unpack_from('<H', raw, res_off)[0]
    pos = res_off + 2
    while pos + 4 <= len(raw):
        rt, cnt = struct.unpack_from('<HH', raw, pos)
        if rt == 0:
            break
        pos += 8
        for _ in range(cnt):
            off, ln, _, _ = struct.unpack_from('<HHHH', raw, pos)
            pos += 12
            if rt == 0x8003:
                chunk = raw[(off << shift):(off << shift) + (ln << shift)]
                w = struct.unpack_from('<i', chunk, 4)[0]
                h = struct.unpack_from('<i', chunk, 8)[0] // 2
                bpp = struct.unpack_from('<H', chunk, 14)[0]
                colors = (1 << bpp) if bpp <= 8 else 0
                dib_sz = 40 + colors * 4 + (w * h * bpp) // 8 + ((w + 31) // 32) * 4 * h
                dib = chunk[:dib_sz]
                os.makedirs(os.path.dirname(os.path.abspath(ico_out_path)), exist_ok=True)
                hdr = struct.pack('<HHH', 0, 1, 1)
                ent = struct.pack('<BBBBHHII', w & 0xFF, h & 0xFF, colors & 0xFF, 0, 1, bpp, len(dib), 22)
                with open(ico_out_path, 'wb') as f:
                    f.write(hdr + ent + dib)
                return True
    return False

THUNK_SEL = 0x7FF8  # Synthetic selector for Win16 API thunks

REG32 = ['eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi']
CC_NAMES = ['o', 'no', 'b', 'ae', 'e', 'ne', 'be', 'a', 's', 'ns', 'p', 'np', 'l', 'ge', 'le', 'g']
SEG_NAMES = ['es', 'cs', 'ss', 'ds', 'fs', 'gs']

# ---------------------------------------------------------------------------
# NE Executable Loader
# ---------------------------------------------------------------------------
class NEModule:
    def __init__(self, path):
        self.path = path
        self.raw = open(path, 'rb').read()
        ne = struct.unpack_from('<I', self.raw, 0x3c)[0]
        assert self.raw[ne:ne+2] == b'NE'
        self.ne = ne

        self.cseg, self.cref = struct.unpack_from('<HH', self.raw, ne + 0x1c)
        (self.off_seg, self.off_rsrc, self.off_resname,
         self.off_modref, self.off_impname, self.off_nonres) = struct.unpack_from('<HHHHHH', self.raw, ne + 0x22)
        self.off_entry, self.sz_entry = struct.unpack_from('<HH', self.raw, ne + 0x04)
        self.entry_ip, self.entry_cs, self.entry_sp, self.entry_ss = struct.unpack_from('<HHHH', self.raw, ne + 0x14)
        self.auto_ds = struct.unpack_from('<H', self.raw, ne + 0x0e)[0]
        self.align_shift = struct.unpack_from('<H', self.raw, ne + 0x32)[0] or 9

        # Module references
        self.mod_names = []
        for i in range(self.cref):
            no = struct.unpack_from('<H', self.raw, ne + self.off_modref + i * 2)[0]
            p = ne + self.off_impname + no
            self.mod_names.append(self.raw[p+1:p+1+self.raw[p]].decode('latin1').upper())

        # Load segments (1-based indexing)
        self.segs = {}       # seg_idx -> bytearray (actual_len, or 65536 for DATA)
        self.seg_info = {}   # seg_idx -> dict
        self.reloc_map = defaultdict(dict)  # seg_idx -> { offset: reloc_info }
        self.far_targets = set()            # (seg_idx, off) discovered from internal relocs
        self.thunks = {}                    # (mod_name, ord_or_name) -> thunk_id
        self.thunk_list = []                # [(thunk_id, mod_name, ord_or_name)]

        def get_thunk(mod, sym):
            key = (mod, sym)
            if key not in self.thunks:
                tid = len(self.thunk_list)
                self.thunks[key] = tid
                self.thunk_list.append((tid, mod, sym))
            return self.thunks[key]

        for idx in range(1, self.cseg + 1):
            s = ne + self.off_seg + (idx - 1) * 8
            sec_off, seg_len, flags, min_alloc = struct.unpack_from('<HHHH', self.raw, s)
            file_off = sec_off << self.align_shift
            actual_len = 65536 if (seg_len == 0 and sec_off != 0) else seg_len
            is_data = (flags & 1) != 0
            alloc_sz = 65536 if is_data else max(actual_len, min_alloc)
            buf = bytearray(alloc_sz)
            if sec_off != 0 and actual_len > 0:
                buf[0:actual_len] = self.raw[file_off:file_off+actual_len]
            self.segs[idx] = buf
            self.seg_info[idx] = {
                'idx': idx,
                'sel': idx << 3,
                'is_data': is_data,
                'len': actual_len,
                'alloc_sz': alloc_sz,
                'flags': flags,
            }

        # Parse & apply NE relocations (walking NE offset chains!)
        for idx in range(1, self.cseg + 1):
            s = ne + self.off_seg + (idx - 1) * 8
            sec_off, seg_len, flags, min_alloc = struct.unpack_from('<HHHH', self.raw, s)
            if not (flags & 0x100) or sec_off == 0:
                continue
            file_off = sec_off << self.align_shift
            actual_len = 65536 if seg_len == 0 else seg_len
            rpos = file_off + actual_len
            nrel = struct.unpack_from('<H', self.raw, rpos)[0]
            rpos += 2
            buf = self.segs[idx]

            for k in range(nrel):
                src_type, rflags, src_off, ref_idx, ref_val = struct.unpack_from('<BBHHH', self.raw, rpos + k * 8)
                rt = rflags & 3
                additive = (rflags & 4) != 0

                # Resolve target (sel, off)
                if rt == 0:  # INTERNALREF
                    if ref_idx == 0xFF:
                        raise ValueError('Movable entry internalref not expected')
                    t_sel = ref_idx << 3
                    t_off = ref_val
                    kind = ('internal', ref_idx, t_off)
                elif rt == 1:  # IMPORTORDINAL
                    mname = self.mod_names[ref_idx - 1]
                    if mname == 'KERNEL' and ref_val == 113:  # __AHSHIFT constant = 3
                        t_sel = 0; t_off = 3
                        kind = ('const', mname, ref_val, 3)
                    elif mname == 'KERNEL' and ref_val == 114:  # __AHINCR constant = 8
                        t_sel = 0; t_off = 8
                        kind = ('const', mname, ref_val, 8)
                    else:
                        tid = get_thunk(mname, ref_val)
                        t_sel = THUNK_SEL
                        t_off = tid * 4
                        kind = ('import', mname, ref_val, tid)
                elif rt == 2:  # IMPORTNAME
                    mname = self.mod_names[ref_idx - 1]
                    np = ne + self.off_impname + ref_val
                    sname = self.raw[np+1:np+1+self.raw[np]].decode('latin1')
                    tid = get_thunk(mname, sname)
                    t_sel = THUNK_SEL
                    t_off = tid * 4
                    kind = ('import', mname, sname, tid)
                else:
                    raise ValueError(f'Unsupported NE reloc target type {rt}')

                # Walk offset chain (or single offset if additive)
                cur = src_off
                visited_chain = set()
                while cur != 0xFFFF and cur not in visited_chain and cur < len(buf):
                    visited_chain.add(cur)
                    nxt = 0xFFFF if additive else struct.unpack_from('<H', buf, cur)[0]

                    if src_type == 2:  # SEGMENT (16-bit selector)
                        val = (struct.unpack_from('<H', buf, cur)[0] + t_sel) & 0xFFFF if additive else t_sel
                        struct.pack_into('<H', buf, cur, val)
                    elif src_type == 3:  # POINTER (16:16 off:seg)
                        if additive:
                            ov = (struct.unpack_from('<H', buf, cur)[0] + t_off) & 0xFFFF
                            sv = (struct.unpack_from('<H', buf, cur + 2)[0] + t_sel) & 0xFFFF
                            struct.pack_into('<HH', buf, cur, ov, sv)
                        else:
                            struct.pack_into('<HH', buf, cur, t_off, t_sel)
                        if rt == 0 and not self.seg_info[ref_idx]['is_data']:
                            self.far_targets.add((ref_idx, t_off))
                    elif src_type == 5:  # OFFSET (16-bit offset)
                        if additive:
                            ov = (struct.unpack_from('<H', buf, cur)[0] + t_off) & 0xFFFF
                            struct.pack_into('<H', buf, cur, ov)
                        else:
                            struct.pack_into('<H', buf, cur, t_off)
                    else:
                        raise ValueError(f'Unsupported NE reloc src_type {src_type}')

                    self.reloc_map[idx][cur] = (src_type, kind, t_sel, t_off)
                    cur = nxt

        # Parse Entry Table (exports)
        self.exports = {}  # ord -> (seg_idx, off)
        ep = ne + self.off_entry
        ep_end = ep + self.sz_entry
        ord_num = 1
        while ep < ep_end:
            cnt = self.raw[ep]; ep += 1
            if cnt == 0: break
            seg_ind = self.raw[ep]; ep += 1
            if seg_ind == 0:
                ord_num += cnt
            elif seg_ind == 0xFF:
                for _ in range(cnt):
                    seg = self.raw[ep + 3]
                    off = struct.unpack_from('<H', self.raw, ep + 4)[0]
                    self.exports[ord_num] = (seg, off)
                    ep += 6; ord_num += 1
            else:
                for _ in range(cnt):
                    off = struct.unpack_from('<H', self.raw, ep + 1)[0]
                    self.exports[ord_num] = (seg_ind, off)
                    ep += 3; ord_num += 1


# ---------------------------------------------------------------------------
# 16-bit x86 (+386 prefix + x87) Decoder
# ---------------------------------------------------------------------------
class Op16:
    __slots__ = ('kind', 'size', 'reg', 'base', 'index', 'scale', 'disp', 'imm', 'seg_ovr', 'addr32', 'far_seg', 'far_off')
    def __init__(self, kind, size=2, reg=None, base=None, index=None, scale=1, disp=0, imm=0,
                 seg_ovr=None, addr32=False, far_seg=0, far_off=0):
        self.kind = kind      # 'reg', 'seg', 'mem', 'imm', 'rel', 'far', 'st'
        self.size = size      # 1, 2, 4, 8, 10
        self.reg = reg
        self.base = base
        self.index = index
        self.scale = scale
        self.disp = disp
        self.imm = imm
        self.seg_ovr = seg_ovr
        self.addr32 = addr32
        self.far_seg = far_seg
        self.far_off = far_off

class Insn16:
    __slots__ = ('seg', 'off', 'length', 'mnem', 'ops', 'rep', 'op_size', 'addr32', 'seg_ovr', 'raw')
    def __init__(self, seg, off, length, mnem, ops, rep=None, op_size=2, addr32=False, seg_ovr=None, raw=b''):
        self.seg = seg
        self.off = off
        self.length = length
        self.mnem = mnem
        self.ops = ops
        self.rep = rep
        self.op_size = op_size
        self.addr32 = addr32
        self.seg_ovr = seg_ovr
        self.raw = raw


class X86Decoder16:
    def __init__(self, ne_mod, seg_idx):
        self.ne = ne_mod
        self.seg_idx = seg_idx
        self.buf = ne_mod.segs[seg_idx]
        self.limit = ne_mod.seg_info[seg_idx]['len']

    def u8(self, p): return self.buf[p]
    def s8(self, p): return struct.unpack_from('<b', self.buf, p)[0]
    def u16(self, p): return struct.unpack_from('<H', self.buf, p)[0]
    def s16(self, p): return struct.unpack_from('<h', self.buf, p)[0]
    def u32(self, p): return struct.unpack_from('<I', self.buf, p)[0]
    def s32(self, p): return struct.unpack_from('<i', self.buf, p)[0]

    def decode_modrm(self, p, rm_size, seg_ovr, addr32):
        modrm = self.u8(p); p += 1
        mod = (modrm >> 6) & 3
        reg = (modrm >> 3) & 7
        rm = modrm & 7
        if mod == 3:
            return p, reg, Op16('reg', rm_size, reg=rm)

        if not addr32:
            if mod == 0 and rm == 6:
                disp = self.u16(p); p += 2
                return p, reg, Op16('mem', rm_size, disp=disp, seg_ovr=seg_ovr, addr32=False)
            bmap = [(3, 6), (3, 7), (5, 6), (5, 7), (6, None), (7, None), (5, None), (3, None)]
            b, idx = bmap[rm]
            disp = 0
            if mod == 1: disp = self.s8(p); p += 1
            elif mod == 2: disp = self.s16(p); p += 2
            return p, reg, Op16('mem', rm_size, base=b, index=idx, scale=1, disp=disp, seg_ovr=seg_ovr, addr32=False)
        else:
            base = index = None
            scale = 1; disp = 0
            if rm == 4:
                sib = self.u8(p); p += 1
                scale = 1 << ((sib >> 6) & 3)
                si = (sib >> 3) & 7; sb = sib & 7
                if si != 4: index = si
                if sb == 5 and mod == 0: disp = self.u32(p); p += 4
                else:
                    base = sb
                    if mod == 1: disp = self.s8(p); p += 1
                    elif mod == 2: disp = self.s32(p); p += 4
            elif mod == 0 and rm == 5:
                disp = self.u32(p); p += 4
            else:
                base = rm
                if mod == 1: disp = self.s8(p); p += 1
                elif mod == 2: disp = self.s32(p); p += 4
            return p, reg, Op16('mem', rm_size, base=base, index=index, scale=scale, disp=disp, seg_ovr=seg_ovr, addr32=True)

    def decode(self, off):
        start_p = off
        p = off
        op_size = 2
        addr32 = False
        seg_ovr = None
        rep = None

        while True:
            b = self.u8(p)
            if b == 0x66: op_size = 4; p += 1
            elif b == 0x67: addr32 = True; p += 1
            elif b == 0x26: seg_ovr = 'es'; p += 1
            elif b == 0x2E: seg_ovr = 'cs'; p += 1
            elif b == 0x36: seg_ovr = 'ss'; p += 1
            elif b == 0x3E: seg_ovr = 'ds'; p += 1
            elif b == 0x64: seg_ovr = 'fs'; p += 1
            elif b == 0x65: seg_ovr = 'gs'; p += 1
            elif b == 0xF0: p += 1
            elif b == 0xF2: rep = 'repne'; p += 1
            elif b == 0xF3: rep = 'rep'; p += 1
            else: break

        op = self.u8(p); p += 1

        def fin(m, o):
            return Insn16(self.seg_idx, start_p, p - start_p, m, o, rep=rep, op_size=op_size, addr32=addr32, seg_ovr=seg_ovr, raw=bytes(self.buf[start_p:p]))

        def read_imm(sz):
            nonlocal p
            if sz == 1: v = self.u8(p); p += 1; return v
            elif sz == 2: v = self.u16(p); p += 2; return v
            else: v = self.u32(p); p += 4; return v

        def read_simm(sz):
            nonlocal p
            if sz == 1: v = self.s8(p); p += 1; return v
            elif sz == 2: v = self.s16(p); p += 2; return v
            else: v = self.s32(p); p += 4; return v

        alu_ops = ['add', 'or', 'adc', 'sbb', 'and', 'sub', 'xor', 'cmp']
        if op < 0x40 and (op & 7) < 6:
            alu = alu_ops[(op >> 3) & 7]
            sub = op & 7
            if sub == 0:
                p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
                return fin(alu, [rm, Op16('reg', 1, reg=reg)])
            elif sub == 1:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin(alu, [rm, Op16('reg', op_size, reg=reg)])
            elif sub == 2:
                p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
                return fin(alu, [Op16('reg', 1, reg=reg), rm])
            elif sub == 3:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin(alu, [Op16('reg', op_size, reg=reg), rm])
            elif sub == 4:
                return fin(alu, [Op16('reg', 1, reg=0), Op16('imm', 1, imm=read_imm(1))])
            elif sub == 5:
                return fin(alu, [Op16('reg', op_size, reg=0), Op16('imm', op_size, imm=read_imm(op_size))])

        if op == 0x06: return fin('push', [Op16('seg', 2, reg=0)]) # es
        if op == 0x07: return fin('pop',  [Op16('seg', 2, reg=0)])
        if op == 0x0E: return fin('push', [Op16('seg', 2, reg=1)]) # cs
        if op == 0x16: return fin('push', [Op16('seg', 2, reg=2)]) # ss
        if op == 0x17: return fin('pop',  [Op16('seg', 2, reg=2)])
        if op == 0x1E: return fin('push', [Op16('seg', 2, reg=3)]) # ds
        if op == 0x1F: return fin('pop',  [Op16('seg', 2, reg=3)])

        if op == 0x0F:
            op2 = self.u8(p); p += 1
            if op2 == 0x00:
                p, reg, rm = self.decode_modrm(p, 2, seg_ovr, addr32)
                if reg in (4, 5): return fin('verr' if reg == 4 else 'verw', [rm])
                return fin('nop', [])
            if op2 == 0x02:
                p, reg, rm = self.decode_modrm(p, 2, seg_ovr, addr32)
                return fin('lar', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0x03:
                p, reg, rm = self.decode_modrm(p, 2, seg_ovr, addr32)
                return fin('lsl', [Op16('reg', op_size, reg=reg), rm])
            if 0x80 <= op2 <= 0x8F:
                rel = read_simm(op_size)
                t = (start_p + (p - start_p) + rel) & 0xFFFF
                return fin('j' + CC_NAMES[op2 & 0xF], [Op16('rel', op_size, imm=t)])
            if 0x90 <= op2 <= 0x9F:
                p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
                return fin('set' + CC_NAMES[op2 & 0xF], [rm])
            if op2 == 0xAF:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('imul', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0xB6:
                p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
                return fin('movzx', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0xB7:
                p, reg, rm = self.decode_modrm(p, 2, seg_ovr, addr32)
                return fin('movzx', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0xBE:
                p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
                return fin('movsx', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0xBF:
                p, reg, rm = self.decode_modrm(p, 2, seg_ovr, addr32)
                return fin('movsx', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0xA4:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('shld', [rm, Op16('reg', op_size, reg=reg), Op16('imm', 1, imm=read_imm(1))])
            if op2 == 0xA5:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('shld', [rm, Op16('reg', op_size, reg=reg), Op16('reg', 1, reg=1)])
            if op2 == 0xAC:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('shrd', [rm, Op16('reg', op_size, reg=reg), Op16('imm', 1, imm=read_imm(1))])
            if op2 == 0xAD:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('shrd', [rm, Op16('reg', op_size, reg=reg), Op16('reg', 1, reg=1)])
            if op2 == 0xA3:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('bt', [rm, Op16('reg', op_size, reg=reg)])
            if op2 == 0xAB:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('bts', [rm, Op16('reg', op_size, reg=reg)])
            if op2 == 0xB3:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('btr', [rm, Op16('reg', op_size, reg=reg)])
            if op2 == 0xBB:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('btc', [rm, Op16('reg', op_size, reg=reg)])
            if op2 == 0xBA:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                bm = {4:'bt',5:'bts',6:'btr',7:'btc'}[reg]
                return fin(bm, [rm, Op16('imm', 1, imm=read_imm(1))])
            if op2 == 0xBC:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('bsf', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0xBD:
                p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
                return fin('bsr', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0xA0: return fin('push', [Op16('seg', 2, reg=4)])
            if op2 == 0xA1: return fin('pop',  [Op16('seg', 2, reg=4)])
            if op2 == 0xA8: return fin('push', [Op16('seg', 2, reg=5)])
            if op2 == 0xA9: return fin('pop',  [Op16('seg', 2, reg=5)])
            if op2 == 0xB4:
                p, reg, rm = self.decode_modrm(p, 4, seg_ovr, addr32)
                return fin('lfs', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0xB5:
                p, reg, rm = self.decode_modrm(p, 4, seg_ovr, addr32)
                return fin('lgs', [Op16('reg', op_size, reg=reg), rm])
            if op2 == 0xB2:
                p, reg, rm = self.decode_modrm(p, 4, seg_ovr, addr32)
                return fin('lss', [Op16('reg', op_size, reg=reg), rm])
            raise ValueError(f'Unsupported 0F {op2:02X} at seg {self.seg_idx}:0x{start_p:04X}')

        if op == 0x27: return fin('daa', [])
        if op == 0x2F: return fin('das', [])
        if op == 0x37: return fin('aaa', [])
        if op == 0x3F: return fin('aas', [])
        if 0x40 <= op <= 0x47: return fin('inc', [Op16('reg', op_size, reg=op - 0x40)])
        if 0x48 <= op <= 0x4F: return fin('dec', [Op16('reg', op_size, reg=op - 0x48)])
        if 0x50 <= op <= 0x57: return fin('push', [Op16('reg', op_size, reg=op - 0x50)])
        if 0x58 <= op <= 0x5F: return fin('pop', [Op16('reg', op_size, reg=op - 0x58)])
        if op == 0x60: return fin('pushad' if op_size == 4 else 'pusha', [])
        if op == 0x61: return fin('popad' if op_size == 4 else 'popa', [])
        if op == 0x68: return fin('push', [Op16('imm', op_size, imm=read_imm(op_size))])
        if op == 0x69:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin('imul', [Op16('reg', op_size, reg=reg), rm, Op16('imm', op_size, imm=read_simm(op_size))])
        if op == 0x6A:
            imm = read_simm(1) & ((1 << (op_size * 8)) - 1)
            return fin('push', [Op16('imm', op_size, imm=imm)])
        if op == 0x6B:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin('imul', [Op16('reg', op_size, reg=reg), rm, Op16('imm', op_size, imm=read_simm(1))])
        if 0x70 <= op <= 0x7F:
            rel = read_simm(1)
            t = (start_p + (p - start_p) + rel) & 0xFFFF
            return fin('j' + CC_NAMES[op & 0xF], [Op16('rel', 1, imm=t)])
        if op in (0x80, 0x82):
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            return fin(alu_ops[reg], [rm, Op16('imm', 1, imm=read_imm(1))])
        if op == 0x81:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin(alu_ops[reg], [rm, Op16('imm', op_size, imm=read_imm(op_size))])
        if op == 0x83:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            imm = read_simm(1) & ((1 << (op_size * 8)) - 1)
            return fin(alu_ops[reg], [rm, Op16('imm', op_size, imm=imm)])
        if op == 0x84:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            return fin('test', [rm, Op16('reg', 1, reg=reg)])
        if op == 0x85:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin('test', [rm, Op16('reg', op_size, reg=reg)])
        if op == 0x86:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            return fin('xchg', [rm, Op16('reg', 1, reg=reg)])
        if op == 0x87:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin('xchg', [rm, Op16('reg', op_size, reg=reg)])
        if op == 0x88:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            return fin('mov', [rm, Op16('reg', 1, reg=reg)])
        if op == 0x89:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin('mov', [rm, Op16('reg', op_size, reg=reg)])
        if op == 0x8A:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            return fin('mov', [Op16('reg', 1, reg=reg), rm])
        if op == 0x8B:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin('mov', [Op16('reg', op_size, reg=reg), rm])
        if op == 0x8C:
            p, reg, rm = self.decode_modrm(p, 2, seg_ovr, addr32)
            return fin('mov', [rm, Op16('seg', 2, reg=reg)])
        if op == 0x8D:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin('lea', [Op16('reg', op_size, reg=reg), rm])
        if op == 0x8E:
            p, reg, rm = self.decode_modrm(p, 2, seg_ovr, addr32)
            return fin('mov', [Op16('seg', 2, reg=reg), rm])
        if op == 0x8F:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin('pop', [rm])
        if op == 0x90: return fin('nop', [])
        if 0x91 <= op <= 0x97: return fin('xchg', [Op16('reg', op_size, reg=0), Op16('reg', op_size, reg=op - 0x90)])
        if op == 0x98: return fin('cwde' if op_size == 4 else 'cbw', [])
        if op == 0x99: return fin('cdq' if op_size == 4 else 'cwd', [])
        if op == 0x9A:
            foff = read_imm(op_size)
            fseg = read_imm(2)
            return fin('callf', [Op16('far', 4, far_seg=fseg, far_off=foff)])
        if op == 0x9B: return fin('wait', [])
        if op == 0x9C: return fin('pushfd' if op_size == 4 else 'pushf', [])
        if op == 0x9D: return fin('popfd' if op_size == 4 else 'popf', [])
        if op == 0x9E: return fin('sahf', [])
        if op == 0x9F: return fin('lahf', [])
        if op == 0xA0:
            disp = self.u32(p) if addr32 else self.u16(p); p += (4 if addr32 else 2)
            return fin('mov', [Op16('reg', 1, reg=0), Op16('mem', 1, disp=disp, seg_ovr=seg_ovr, addr32=addr32)])
        if op == 0xA1:
            disp = self.u32(p) if addr32 else self.u16(p); p += (4 if addr32 else 2)
            return fin('mov', [Op16('reg', op_size, reg=0), Op16('mem', op_size, disp=disp, seg_ovr=seg_ovr, addr32=addr32)])
        if op == 0xA2:
            disp = self.u32(p) if addr32 else self.u16(p); p += (4 if addr32 else 2)
            return fin('mov', [Op16('mem', 1, disp=disp, seg_ovr=seg_ovr, addr32=addr32), Op16('reg', 1, reg=0)])
        if op == 0xA3:
            disp = self.u32(p) if addr32 else self.u16(p); p += (4 if addr32 else 2)
            return fin('mov', [Op16('mem', op_size, disp=disp, seg_ovr=seg_ovr, addr32=addr32), Op16('reg', op_size, reg=0)])
        if op == 0xA4: return fin('movsb', [])
        if op == 0xA5: return fin('movsd' if op_size == 4 else 'movsw', [])
        if op == 0xA6: return fin('cmpsb', [])
        if op == 0xA7: return fin('cmpsd' if op_size == 4 else 'cmpsw', [])
        if op == 0xA8: return fin('test', [Op16('reg', 1, reg=0), Op16('imm', 1, imm=read_imm(1))])
        if op == 0xA9: return fin('test', [Op16('reg', op_size, reg=0), Op16('imm', op_size, imm=read_imm(op_size))])
        if op == 0xAA: return fin('stosb', [])
        if op == 0xAB: return fin('stosd' if op_size == 4 else 'stosw', [])
        if op == 0xAC: return fin('lodsb', [])
        if op == 0xAD: return fin('lodsd' if op_size == 4 else 'lodsw', [])
        if op == 0xAE: return fin('scasb', [])
        if op == 0xAF: return fin('scasd' if op_size == 4 else 'scasw', [])
        if 0xB0 <= op <= 0xB7: return fin('mov', [Op16('reg', 1, reg=op - 0xB0), Op16('imm', 1, imm=read_imm(1))])
        if 0xB8 <= op <= 0xBF: return fin('mov', [Op16('reg', op_size, reg=op - 0xB8), Op16('imm', op_size, imm=read_imm(op_size))])

        shift_ops = ['rol', 'ror', 'rcl', 'rcr', 'shl', 'shr', 'shl', 'sar']
        if op == 0xC0:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            return fin(shift_ops[reg], [rm, Op16('imm', 1, imm=read_imm(1))])
        if op == 0xC1:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin(shift_ops[reg], [rm, Op16('imm', 1, imm=read_imm(1))])
        if op == 0xC2: return fin('ret',  [Op16('imm', 2, imm=read_imm(2))])
        if op == 0xC3: return fin('ret',  [])
        if op == 0xC4:
            p, reg, rm = self.decode_modrm(p, 4, seg_ovr, addr32)
            return fin('les', [Op16('reg', op_size, reg=reg), rm])
        if op == 0xC5:
            p, reg, rm = self.decode_modrm(p, 4, seg_ovr, addr32)
            return fin('lds', [Op16('reg', op_size, reg=reg), rm])
        if op == 0xC6:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            return fin('mov', [rm, Op16('imm', 1, imm=read_imm(1))])
        if op == 0xC7:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin('mov', [rm, Op16('imm', op_size, imm=read_imm(op_size))])
        if op == 0xC8:
            i1 = read_imm(2); i2 = read_imm(1)
            return fin('enter', [Op16('imm', 2, imm=i1), Op16('imm', 1, imm=i2)])
        if op == 0xC9: return fin('leave', [])
        if op == 0xCA: return fin('retf', [Op16('imm', 2, imm=read_imm(2))])
        if op == 0xCB: return fin('retf', [])
        if op == 0xCC: return fin('int3', [])
        if op == 0xCD: return fin('int', [Op16('imm', 1, imm=read_imm(1))])
        if op == 0xCF: return fin('iret', [])
        if op == 0xD0:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            return fin(shift_ops[reg], [rm, Op16('imm', 1, imm=1)])
        if op == 0xD1:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin(shift_ops[reg], [rm, Op16('imm', 1, imm=1)])
        if op == 0xD2:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            return fin(shift_ops[reg], [rm, Op16('reg', 1, reg=1)])
        if op == 0xD3:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            return fin(shift_ops[reg], [rm, Op16('reg', 1, reg=1)])
        if op == 0xD4: return fin('aam', [Op16('imm', 1, imm=read_imm(1))])
        if op == 0xD5: return fin('aad', [Op16('imm', 1, imm=read_imm(1))])
        if op == 0xD6: return fin('salc', [])
        if op == 0xD7: return fin('xlatb', [])
        if 0xD8 <= op <= 0xDF:
            return self.decode_fpu(start_p, op, p, seg_ovr, addr32)
        if op == 0xE0:
            rel = read_simm(1); t = (start_p + (p - start_p) + rel) & 0xFFFF
            return fin('loopne', [Op16('rel', 1, imm=t)])
        if op == 0xE1:
            rel = read_simm(1); t = (start_p + (p - start_p) + rel) & 0xFFFF
            return fin('loope', [Op16('rel', 1, imm=t)])
        if op == 0xE2:
            rel = read_simm(1); t = (start_p + (p - start_p) + rel) & 0xFFFF
            return fin('loop', [Op16('rel', 1, imm=t)])
        if op == 0xE3:
            rel = read_simm(1); t = (start_p + (p - start_p) + rel) & 0xFFFF
            return fin('jcxz', [Op16('rel', 1, imm=t)])
        if op == 0xE8:
            rel = read_simm(op_size); t = (start_p + (p - start_p) + rel) & 0xFFFF
            return fin('call', [Op16('rel', op_size, imm=t)])
        if op == 0xE9:
            rel = read_simm(op_size); t = (start_p + (p - start_p) + rel) & 0xFFFF
            return fin('jmp', [Op16('rel', op_size, imm=t)])
        if op == 0xEA:
            foff = read_imm(op_size); fseg = read_imm(2)
            return fin('jmpf', [Op16('far', 4, far_seg=fseg, far_off=foff)])
        if op == 0xEB:
            rel = read_simm(1); t = (start_p + (p - start_p) + rel) & 0xFFFF
            return fin('jmp', [Op16('rel', 1, imm=t)])
        if op == 0xF5: return fin('cmc', [])
        if op == 0xF6:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            if reg in (0, 1): return fin('test', [rm, Op16('imm', 1, imm=read_imm(1))])
            return fin({2:'not',3:'neg',4:'mul',5:'imul1',6:'div',7:'idiv'}[reg], [rm])
        if op == 0xF7:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            if reg in (0, 1): return fin('test', [rm, Op16('imm', op_size, imm=read_imm(op_size))])
            return fin({2:'not',3:'neg',4:'mul',5:'imul1',6:'div',7:'idiv'}[reg], [rm])
        if op == 0xF8: return fin('clc', [])
        if op == 0xF9: return fin('stc', [])
        if op == 0xFA: return fin('cli', [])
        if op == 0xFB: return fin('sti', [])
        if op == 0xFC: return fin('cld', [])
        if op == 0xFD: return fin('std', [])
        if op == 0xFE:
            p, reg, rm = self.decode_modrm(p, 1, seg_ovr, addr32)
            if reg == 0: return fin('inc', [rm])
            if reg == 1: return fin('dec', [rm])
            raise ValueError(f'Unsupported FE /{reg} at seg {self.seg_idx}:0x{start_p:04X}')
        if op == 0xFF:
            p, reg, rm = self.decode_modrm(p, op_size, seg_ovr, addr32)
            if reg == 0: return fin('inc', [rm])
            if reg == 1: return fin('dec', [rm])
            if reg == 2: return fin('call', [rm])
            if reg == 3:
                rm.size = 4
                return fin('callf', [rm])
            if reg == 4: return fin('jmp', [rm])
            if reg == 5:
                rm.size = 4
                return fin('jmpf', [rm])
            if reg == 6: return fin('push', [rm])
            raise ValueError(f'Unsupported FF /{reg} at seg {self.seg_idx}:0x{start_p:04X}')
        raise ValueError(f'Unsupported opcode 0x{op:02X} at seg {self.seg_idx}:0x{start_p:04X}')

    def decode_fpu(self, start_p, op, p, seg_ovr, addr32):
        modrm = self.u8(p)
        mod = (modrm >> 6) & 3
        reg = (modrm >> 3) & 7
        rm = modrm & 7
        def fin(m, o, np):
            return Insn16(self.seg_idx, start_p, np - start_p, m, o, op_size=2, addr32=addr32, seg_ovr=seg_ovr, raw=bytes(self.buf[start_p:np]))
        if mod != 3:
            mem_sz = {0xD8:4,0xD9:4,0xDA:4,0xDB:4,0xDC:8,0xDD:8,0xDE:2,0xDF:2}[op]
            if op == 0xD9 and reg in (5,7): mem_sz = 2
            elif op == 0xDB and reg in (5,7): mem_sz = 10
            elif op == 0xDD and reg == 7: mem_sz = 2
            elif op == 0xDF and reg in (4,6): mem_sz = 10
            elif op == 0xDF and reg in (5,7): mem_sz = 8
            p2, _, mem = self.decode_modrm(p, mem_sz, seg_ovr, addr32)
            if op == 0xD8: return fin(['fadd_m32','fmul_m32','fcom_m32','fcomp_m32','fsub_m32','fsubr_m32','fdiv_m32','fdivr_m32'][reg], [mem], p2)
            if op == 0xD9: return fin({0:'fld_m32',2:'fst_m32',3:'fstp_m32',4:'fldenv',5:'fldcw',6:'fnstenv',7:'fnstcw'}[reg], [mem], p2)
            if op == 0xDA: return fin(['fiadd_m32','fimul_m32','ficom_m32','ficomp_m32','fisub_m32','fisubr_m32','fidiv_m32','fidivr_m32'][reg], [mem], p2)
            if op == 0xDB: return fin({0:'fild_m32',2:'fist_m32',3:'fistp_m32',5:'fld_m80',7:'fstp_m80'}[reg], [mem], p2)
            if op == 0xDC: return fin(['fadd_m64','fmul_m64','fcom_m64','fcomp_m64','fsub_m64','fsubr_m64','fdiv_m64','fdivr_m64'][reg], [mem], p2)
            if op == 0xDD: return fin({0:'fld_m64',2:'fst_m64',3:'fstp_m64',4:'frstor',6:'fnsave',7:'fnstsw_m16'}[reg], [mem], p2)
            if op == 0xDE: return fin(['fiadd_m16','fimul_m16','ficom_m16','ficomp_m16','fisub_m16','fisubr_m16','fidiv_m16','fidivr_m16'][reg], [mem], p2)
            if op == 0xDF: return fin({0:'fild_m16',2:'fist_m16',3:'fistp_m16',4:'fbld',5:'fild_m64',6:'fbstp',7:'fistp_m64'}[reg], [mem], p2)
        else:
            p2 = p + 1
            sti = Op16('st', 8, reg=rm)
            if op == 0xD8: return fin(['fadd_st0_sti','fmul_st0_sti','fcom_sti','fcomp_sti','fsub_st0_sti','fsubr_st0_sti','fdiv_st0_sti','fdivr_st0_sti'][reg], [sti], p2)
            if op == 0xD9:
                if reg == 0: return fin('fld_sti', [sti], p2)
                if reg == 1: return fin('fxch', [sti], p2)
                if modrm == 0xD0: return fin('fnop', [], p2)
                tbl = {0xE0:'fchs',0xE1:'fabs',0xE4:'ftst',0xE5:'fxam',0xE8:'fld1',0xEB:'fldpi',0xEE:'fldz',
                       0xF2:'fptan',0xF3:'fpatan',0xF8:'fprem',0xFA:'fsqrt',0xFC:'frndint',0xFE:'fsin',0xFF:'fcos'}
                if modrm in tbl: return fin(tbl[modrm], [], p2)
            if op == 0xDB:
                if modrm == 0xE2: return fin('fnclex', [], p2)
                if modrm == 0xE3: return fin('fninit', [], p2)
            if op == 0xDC: return fin(['fadd_sti_st0','fmul_sti_st0','fcom_sti','fcomp_sti','fsubr_sti_st0','fsub_sti_st0','fdivr_sti_st0','fdiv_sti_st0'][reg], [sti], p2)
            if op == 0xDD: return fin({0:'ffree',2:'fst_sti',3:'fstp_sti',4:'fucom_sti',5:'fucomp_sti'}[reg], [sti], p2)
            if op == 0xDE:
                if modrm == 0xD9: return fin('fcompp', [], p2)
                return fin({0:'faddp_sti',1:'fmulp_sti',4:'fsubrp_sti',5:'fsubp_sti',6:'fdivrp_sti',7:'fdivp_sti'}[reg], [sti], p2)
            if op == 0xDF and modrm == 0xE0: return fin('fnstsw_ax', [], p2)
        raise ValueError(f'Unsupported FPU {op:02X} {modrm:02X} at seg {self.seg_idx}:0x{start_p:04X}')


# ---------------------------------------------------------------------------
# Recursive-Descent Disassembler for All 26 Code Segments
# ---------------------------------------------------------------------------
def analyze_ne(ne):
    func_entries = set()
    func_entries.add((ne.entry_cs, ne.entry_ip))
    for _, (s, o) in ne.exports.items():
        if not ne.seg_info[s]['is_data']:
            func_entries.add((s, o))

    # FAR16 relocations into CODE can be real functions/callbacks OR Borland C++ 16-bit RTTI / xdsc tables!
    speculative_seeds = set()
    for s, o in ne.far_targets:
        if not ne.seg_info[s]['is_data']:
            speculative_seeds.add((s, o))

    decoders = {i: X86Decoder16(ne, i) for i in range(1, ne.cseg + 1) if not ne.seg_info[i]['is_data']}
    insns = {}          # (seg, off) -> Insn16
    switch_tables = {}  # (seg, off) -> [target_offs]
    q = deque()

    def enqueue(seg, off):
        if seg in decoders and 0 <= off < ne.seg_info[seg]['len'] and (seg, off) not in insns:
            q.append((seg, off))

    for s, o in sorted(func_entries):
        enqueue(s, o)

    def drain_definite():
        while q:
            seg, off = q.popleft()
            if (seg, off) in insns:
                continue
            ins = decoders[seg].decode(off)
            insns[(seg, off)] = ins
            noff = off + ins.length
            m = ins.mnem

            if m == 'call':
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    func_entries.add((seg, op0.imm))
                    enqueue(seg, op0.imm)
                enqueue(seg, noff)
            elif m == 'callf':
                op0 = ins.ops[0]
                if op0.kind == 'far' and op0.far_seg != THUNK_SEL:
                    tseg = op0.far_seg >> 3
                    func_entries.add((tseg, op0.far_off))
                    enqueue(tseg, op0.far_off)
                enqueue(seg, noff)
            elif m == 'jmp':
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    enqueue(seg, op0.imm)
                elif op0.kind == 'mem' and op0.seg_ovr == 'cs' and op0.base is not None and op0.disp != 0:
                    disp = op0.disp & 0xFFFF
                    tbl = []
                    seg_len = ne.seg_info[seg]['len']
                    buf = ne.segs[seg]
                    # Check for Borland 16-bit / 32-bit sparse switch loop right before this jmp:
                    #   mov cx, N; mov bx, BASE; ... [add cx, cx; add bx, cx]; jmp cs:[bx + N*2]
                    sparse_n = None
                    sparse_base = None
                    is_sparse_32 = False
                    for back in range(2, 32):
                        bp = off - back
                        if (seg, bp) in insns:
                            bi = insns[(seg, bp)]
                            if bi.mnem == 'mov' and len(bi.ops) == 2 and bi.ops[0].kind == 'reg' and bi.ops[1].kind == 'imm':
                                if bi.ops[0].reg == 1 and bi.ops[0].size == 2 and bi.ops[1].imm * 2 == disp:
                                    sparse_n = bi.ops[1].imm
                                elif bi.ops[0].reg == 3 and bi.ops[0].size == 2:
                                    sparse_base = bi.ops[1].imm
                            elif bi.mnem == 'add' and len(bi.ops) == 2 and bi.ops[0].kind == 'reg' and bi.ops[0].reg == 3 and bi.ops[1].kind == 'imm' and bi.ops[1].imm == 4:
                                is_sparse_32 = True
                    if sparse_n is not None and sparse_base is not None:
                        tpos = (sparse_base + sparse_n * (4 if is_sparse_32 else 2)) & 0xFFFF
                        for k in range(sparse_n):
                            ep = tpos + k * 2
                            if ep + 2 > seg_len: break
                            tv = struct.unpack_from('<H', buf, ep)[0]
                            if tv < seg_len:
                                tbl.append(tv)
                                enqueue(seg, tv)
                    else:
                        # Dense switch table: jmp cs:[bx + table_off]
                        tpos = disp
                        max_n = 128
                        for back in range(2, 20):
                            bp = off - back
                            if (seg, bp) in insns:
                                bi = insns[(seg, bp)]
                                if bi.mnem == 'cmp' and len(bi.ops) == 2 and bi.ops[1].kind == 'imm':
                                    max_n = min(max_n, bi.ops[1].imm + 1)
                                    break
                        for k in range(max_n):
                            ep = tpos + k * 2
                            if ep + 2 > seg_len: break
                            tv = struct.unpack_from('<H', buf, ep)[0]
                            if tv < 0x10 or tv >= seg_len or (tpos <= tv < ep + 2):
                                break
                            tbl.append(tv)
                            enqueue(seg, tv)
                    if tbl:
                        switch_tables[(seg, off)] = tbl
            elif m == 'jmpf':
                op0 = ins.ops[0]
                if op0.kind == 'far' and op0.far_seg != THUNK_SEL:
                    tseg = op0.far_seg >> 3
                    func_entries.add((tseg, op0.far_off))
                    enqueue(tseg, op0.far_off)
            elif m in ('ret', 'retf', 'iret', 'int3'):
                pass
            elif m.startswith('j') or m.startswith('loop'):
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    enqueue(seg, op0.imm)
                enqueue(seg, noff)
            else:
                enqueue(seg, noff)

    def looks_like_valid_func16(seg, start_off):
        if (seg, start_off) in insns:
            return True
        if seg not in decoders:
            return False
        seg_len = ne.seg_info[seg]['len']
        if start_off < 0 or start_off + 2 > seg_len:
            return False
        buf = ne.segs[seg]
        if buf[start_off] == 0 and buf[start_off + 1] == 0:
            return False
        bad_mnems = {'daa', 'das', 'aaa', 'aas', 'aam', 'aad', 'salc', 'int3', 'iret'}
        temp = {}
        tq = deque([start_off])
        zero_adds = 0
        steps = 0
        while tq and steps < 3000:
            o = tq.popleft()
            if o in temp or (seg, o) in insns:
                continue
            if o < 0 or o >= seg_len:
                return False
            try:
                ins = decoders[seg].decode(o)
            except Exception:
                return False
            if ins.mnem in bad_mnems:
                return False
            if ins.mnem == 'int' and ins.ops[0].imm != 0x21:
                return False
            if ins.raw == b'\x00\x00':
                zero_adds += 1
                if zero_adds >= 2:
                    return False
            else:
                zero_adds = 0
            no = o + ins.length
            if no > seg_len:
                return False
            temp[o] = ins
            steps += 1
            m = ins.mnem
            if m in ('call', 'callf'):
                if m == 'call' and ins.ops[0].kind == 'rel' and ins.ops[0].imm >= seg_len:
                    return False
                tq.append(no)
            elif m == 'jmp':
                if ins.ops[0].kind == 'rel':
                    if ins.ops[0].imm >= seg_len: return False
                    tq.append(ins.ops[0].imm)
            elif m in ('jmpf', 'ret', 'retf'):
                pass
            elif m.startswith('j') or m.startswith('loop'):
                if ins.ops[0].kind == 'rel':
                    if ins.ops[0].imm >= seg_len: return False
                    tq.append(ins.ops[0].imm)
                tq.append(no)
            else:
                tq.append(no)
        return len(temp) > 0

    checked = set()
    # Dynamically detect Borland INIT/EXIT table bounds from Seg 1 startup code (mov si, start; mov di, end)
    # and seed any near (type==0) entries in DATA!
    drain_definite()
    if ne.auto_ds in ne.segs:
        ds_buf = ne.segs[ne.auto_ds]
        init_ranges = set()
        # Look for pairs of (mov si, imm16; mov di, imm16) inside Seg 1 entry function
        s1_near = sorted(o for (s, o) in insns if s == 1 and o < 0x140)
        last_si = None
        for o in s1_near:
            ins = insns[(1, o)]
            if ins.mnem == 'mov' and len(ins.ops) == 2 and ins.ops[0].kind == 'reg' and ins.ops[1].kind == 'imm':
                if ins.ops[0].reg == 6:  # SI
                    last_si = ins.ops[1].imm
                elif ins.ops[0].reg == 7 and last_si is not None:  # DI
                    di_v = ins.ops[1].imm
                    if 0 < last_si < di_v <= len(ds_buf) and (di_v - last_si) % 6 == 0 and (di_v - last_si) <= 0x200:
                        init_ranges.add((last_si, di_v))
                    last_si = None
        if not init_ranges:
            init_ranges.add((0x4304, min(0x432E, len(ds_buf))))
        for r_start, r_end in sorted(init_ranges):
            for a in range(r_start, min(r_end, len(ds_buf) - 5), 6):
                typ = ds_buf[a]
                fn_off = struct.unpack_from('<H', ds_buf, a + 2)[0]
                if typ == 0 and fn_off < ne.seg_info[1]['len']:
                    func_entries.add((1, fn_off))
                    enqueue(1, fn_off)

    # Seed any Borland function prologs (push bp; mov bp, sp / inc bp; push bp; mov bp, sp)
    # in code segments to catch near/indirect callbacks passed as immediate offsets (e.g. sprintf putter 1:0x2118)
    for seg_i in decoders:
        sbuf = ne.segs[seg_i]
        slen = ne.seg_info[seg_i]['len']
        pos = 0
        while pos + 3 <= slen:
            if sbuf[pos] == 0x55 and sbuf[pos+1] == 0x8B and sbuf[pos+2] == 0xEC:
                if pos > 0 and sbuf[pos-1] == 0x45:  # inc bp; push bp; mov bp, sp
                    speculative_seeds.add((seg_i, pos - 1))
                else:
                    speculative_seeds.add((seg_i, pos))
            pos += 1

    while True:
        drain_definite()
        new_specs = sorted(speculative_seeds - checked)
        if not new_specs:
            break
        promoted = False
        for s, o in new_specs:
            checked.add((s, o))
            if (s, o) in insns:
                func_entries.add((s, o))
            elif looks_like_valid_func16(s, o):
                func_entries.add((s, o))
                enqueue(s, o)
                promoted = True
        if not promoted:
            break

    # Check for any remaining Borland `jmp cs:[bx+...]` or indirect jmps and report
    ind_jmps = [(k, ins) for k, ins in insns.items() if ins.mnem in ('jmp', 'jmpf') and ins.ops[0].kind != 'rel' and ins.ops[0].kind != 'far']
    print(f'SG1 NE decoded: {len(insns)} insns, {len(func_entries)} func entries, {len(switch_tables)} switch tables, {len(ind_jmps)} indirect jmps, {len(ne.thunk_list)} Win16 thunks')
    for (s, o), ins in ind_jmps[:15]:
        print(f'  ind jmp seg {s:2d}:0x{o:04X} mnem={ins.mnem} seg_ovr={ins.ops[0].seg_ovr} base={ins.ops[0].base} disp=0x{ins.ops[0].disp:04X} tbl={len(switch_tables.get((s,o),[]))}')

    # Partition into functions per segment
    entry_set = set(e for e in func_entries if e in insns)
    functions = {}
    for fe in sorted(entry_set):
        seg, start_off = fe
        visited = set()
        fq = deque([start_off])
        while fq:
            o = fq.popleft()
            if o in visited or (seg, o) not in insns:
                continue
            visited.add(o)
            ins = insns[(seg, o)]
            m = ins.mnem
            no = o + ins.length
            if m in ('call', 'callf'):
                fq.append(no)
            elif m == 'jmp':
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    if (seg, op0.imm) not in entry_set:
                        fq.append(op0.imm)
                elif (seg, o) in switch_tables:
                    for tv in switch_tables[(seg, o)]:
                        fq.append(tv)
            elif m in ('jmpf', 'ret', 'retf', 'iret', 'int3'):
                pass
            elif m.startswith('j') or m.startswith('loop'):
                op0 = ins.ops[0]
                if op0.kind == 'rel' and (seg, op0.imm) not in entry_set:
                    fq.append(op0.imm)
                if (seg, no) not in entry_set:
                    fq.append(no)
            else:
                if (seg, no) not in entry_set:
                    fq.append(no)
        functions[fe] = visited
    return insns, functions, switch_tables


# ---------------------------------------------------------------------------
# C Code Emitter for 16-bit NE
# ---------------------------------------------------------------------------
def c_reg16_read(reg, size):
    if size == 4: return f'ctx->{REG32[reg]}'
    if size == 2: return f'R16(ctx->{REG32[reg]})'
    return f'RL8(ctx->{REG32[reg]})' if reg < 4 else f'RH8(ctx->{REG32[reg-4]})'

def c_reg16_write(reg, size, expr):
    if size == 4: return f'ctx->{REG32[reg]} = ({expr});'
    if size == 2: return f'W16(ctx->{REG32[reg]}, ({expr}));'
    return f'WL8(ctx->{REG32[reg]}, ({expr}));' if reg < 4 else f'WH8(ctx->{REG32[reg-4]}, ({expr}));'

def c_seg_reg(op):
    if op.seg_ovr:
        return f'ctx->{op.seg_ovr}'
    # Default segment: SS if base is BP(5) or SP(4), else DS
    if op.base in (4, 5):
        return 'ctx->ss'
    return 'ctx->ds'

def c_ea16_off(op):
    parts = []
    if not op.addr32:
        if op.base is not None: parts.append(f'R16(ctx->{REG32[op.base]})')
        if op.index is not None: parts.append(f'R16(ctx->{REG32[op.index]})')
        if op.disp != 0 or not parts: parts.append(f'0x{(op.disp & 0xFFFF):X}u')
        return f'(uint16_t)({" + ".join(parts)})'
    else:
        if op.base is not None: parts.append(f'ctx->{REG32[op.base]}')
        if op.index is not None:
            parts.append(f'(ctx->{REG32[op.index]} * {op.scale}u)' if op.scale > 1 else f'ctx->{REG32[op.index]}')
        if op.disp != 0 or not parts: parts.append(f'0x{(op.disp & 0xFFFFFFFF):X}u')
        return f'(uint32_t)({" + ".join(parts)})'

def c_flat_ea(op):
    return f'SEG_ADDR({c_seg_reg(op)}, {c_ea16_off(op)})'

def c_op_read(op, ea_var=None):
    if op.kind == 'reg': return c_reg16_read(op.reg, op.size)
    if op.kind == 'seg': return f'ctx->{SEG_NAMES[op.reg]}'
    if op.kind == 'imm':
        mask = (1 << (op.size * 8)) - 1
        return f'0x{(op.imm & mask):X}u'
    if op.kind == 'mem':
        ea = ea_var if ea_var else c_flat_ea(op)
        fn = {1:'MEM8', 2:'MEM16', 4:'MEM32'}[op.size]
        return f'{fn}({ea})'
    raise ValueError(f'bad read op {op.kind}')

def c_op_write(op, expr, ea_var=None):
    if op.kind == 'reg': return c_reg16_write(op.reg, op.size, expr)
    if op.kind == 'seg': return f'ctx->{SEG_NAMES[op.reg]} = (uint16_t)({expr});'
    if op.kind == 'mem':
        ea = ea_var if ea_var else c_flat_ea(op)
        fn = {1:'W_MEM8', 2:'W_MEM16', 4:'W_MEM32'}[op.size]
        return f'{fn}({ea}, ({expr}));'
    raise ValueError(f'bad write op {op.kind}')

CC_EXPR = {
    'o': '(ctx->of)', 'no': '(!ctx->of)', 'b': '(ctx->cf)', 'ae': '(!ctx->cf)',
    'e': '(ctx->zf)', 'ne': '(!ctx->zf)', 'be': '(ctx->cf || ctx->zf)', 'a': '(!ctx->cf && !ctx->zf)',
    's': '(ctx->sf)', 'ns': '(!ctx->sf)', 'p': '(ctx->pf)', 'np': '(!ctx->pf)',
    'l': '(ctx->sf != ctx->of)', 'ge': '(ctx->sf == ctx->of)',
    'le': '(ctx->zf || (ctx->sf != ctx->of))', 'g': '(!ctx->zf && (ctx->sf == ctx->of))',
}

def emit_insn16(ins, func_offs, entry_set, switch_tables, setjmp_targets, longjmp_targets):
    m = ins.mnem; ops = ins.ops; seg = ins.seg; off = ins.off; noff = (off + ins.length) & 0xFFFF

    def emit_near_jmp(t):
        if t in func_offs: return f'goto L_{t:04X};'
        if (seg, t) in entry_set: return f'fn16_{seg:02d}_{t:04X}(ctx); return;'
        return f'recomp16_call(ctx, ctx->cs, 0x{t:04X}u); return;'

    if m == 'lar':
        return f'{{ uint16_t _s = (uint16_t)({c_op_read(ops[1])}); ctx->zf = (_s != 0); if (ctx->zf) {{ {c_op_write(ops[0], "0xF300u")} }} }}'
    if m == 'lsl':
        return f'{{ uint16_t _s = (uint16_t)({c_op_read(ops[1])}); ctx->zf = (_s != 0); if (ctx->zf) {{ {c_op_write(ops[0], "0xFFFFu")} }} }}'
    if m in ('verr', 'verw'):
        return f'ctx->zf = (({c_op_read(ops[0])}) != 0);'
    if m in ('nop', 'wait', 'fnop', 'cli', 'sti'): return ''
    if m == 'mov': return c_op_write(ops[0], c_op_read(ops[1]))
    if m == 'movzx': return c_op_write(ops[0], f'(uint32_t)({c_op_read(ops[1])})')
    if m == 'movsx':
        st = {1:'int8_t', 2:'int16_t'}[ops[1].size]
        return c_op_write(ops[0], f'(uint32_t)(int32_t)({st})({c_op_read(ops[1])})')
    if m == 'lea': return c_op_write(ops[0], c_ea16_off(ops[1]))
    if m in ('lds', 'les', 'lfs', 'lgs', 'lss'):
        sr = m[1:]
        return f'{{ uint32_t _ea = {c_flat_ea(ops[1])}; {c_op_write(ops[0], "MEM16(_ea)")} ctx->{sr} = MEM16(_ea + 2u); }}'
    if m == 'xchg':
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_flat_ea(ops[0])}; uint32_t _t = {c_op_read(ops[0], "_ea")}; {c_op_write(ops[0], c_op_read(ops[1]), "_ea")} {c_op_write(ops[1], "_t")} }}'
        if ops[1].kind == 'mem':
            return f'{{ uint32_t _ea = {c_flat_ea(ops[1])}; uint32_t _t = {c_op_read(ops[1], "_ea")}; {c_op_write(ops[1], c_op_read(ops[0]), "_ea")} {c_op_write(ops[0], "_t")} }}'
        return f'{{ uint32_t _t = {c_op_read(ops[0])}; {c_op_write(ops[0], c_op_read(ops[1]))} {c_op_write(ops[1], "_t")} }}'

    if m == 'push':
        if ops[0].size == 4: return f'PUSH32_16(ctx, {c_op_read(ops[0])});'
        return f'PUSH16_16(ctx, {c_op_read(ops[0])});'
    if m == 'pop':
        if ops[0].size == 4:
            if ops[0].kind == 'mem': return f'{{ uint32_t _v = POP32_16(ctx); {c_op_write(ops[0], "_v")} }}'
            return c_op_write(ops[0], 'POP32_16(ctx)')
        if ops[0].kind == 'mem': return f'{{ uint16_t _v = POP16_16(ctx); {c_op_write(ops[0], "_v")} }}'
        return c_op_write(ops[0], 'POP16_16(ctx)')
    if m == 'pusha':
        return '{ uint16_t _sp = R16(ctx->esp); PUSH16_16(ctx, R16(ctx->eax)); PUSH16_16(ctx, R16(ctx->ecx)); PUSH16_16(ctx, R16(ctx->edx)); PUSH16_16(ctx, R16(ctx->ebx)); PUSH16_16(ctx, _sp); PUSH16_16(ctx, R16(ctx->ebp)); PUSH16_16(ctx, R16(ctx->esi)); PUSH16_16(ctx, R16(ctx->edi)); }'
    if m == 'popa':
        return '{ W16(ctx->edi, POP16_16(ctx)); W16(ctx->esi, POP16_16(ctx)); W16(ctx->ebp, POP16_16(ctx)); W16(ctx->esp, R16(ctx->esp)+2); W16(ctx->ebx, POP16_16(ctx)); W16(ctx->edx, POP16_16(ctx)); W16(ctx->ecx, POP16_16(ctx)); W16(ctx->eax, POP16_16(ctx)); }'
    if m == 'pushad':
        return '{ uint32_t _sp = ctx->esp; PUSH32_16(ctx, ctx->eax); PUSH32_16(ctx, ctx->ecx); PUSH32_16(ctx, ctx->edx); PUSH32_16(ctx, ctx->ebx); PUSH32_16(ctx, _sp); PUSH32_16(ctx, ctx->ebp); PUSH32_16(ctx, ctx->esi); PUSH32_16(ctx, ctx->edi); }'
    if m == 'popad':
        return '{ ctx->edi = POP32_16(ctx); ctx->esi = POP32_16(ctx); ctx->ebp = POP32_16(ctx); W16(ctx->esp, R16(ctx->esp)+4); ctx->ebx = POP32_16(ctx); ctx->edx = POP32_16(ctx); ctx->ecx = POP32_16(ctx); ctx->eax = POP32_16(ctx); }'
    if m == 'pushf': return 'PUSH16_16(ctx, (uint16_t)get_eflags16(ctx));'
    if m == 'popf':  return 'set_eflags16(ctx, POP16_16(ctx));'
    if m == 'pushfd': return 'PUSH32_16(ctx, get_eflags16(ctx));'
    if m == 'popfd':  return 'set_eflags16(ctx, POP32_16(ctx));'
    if m == 'leave': return '{ W16(ctx->esp, R16(ctx->ebp)); W16(ctx->ebp, POP16_16(ctx)); }'
    if m == 'enter': return f'{{ PUSH16_16(ctx, R16(ctx->ebp)); W16(ctx->ebp, R16(ctx->esp)); W16(ctx->esp, R16(ctx->esp) - 0x{ops[0].imm:X}u); }}'

    if m == 'cbw':  return 'W16(ctx->eax, (uint16_t)(int16_t)(int8_t)RL8(ctx->eax));'
    if m == 'cwde': return 'ctx->eax = (uint32_t)(int32_t)(int16_t)R16(ctx->eax);'
    if m == 'cwd':  return 'W16(ctx->edx, (R16(ctx->eax) & 0x8000u) ? 0xFFFFu : 0u);'
    if m == 'cdq':  return 'ctx->edx = (ctx->eax & 0x80000000u) ? 0xFFFFFFFFu : 0u;'
    if m == 'clc':  return 'ctx->cf = 0;'
    if m == 'stc':  return 'ctx->cf = 1;'
    if m == 'cmc':  return 'ctx->cf ^= 1;'
    if m == 'cld':  return 'ctx->df = 0;'
    if m == 'std':  return 'ctx->df = 1;'
    if m == 'lahf': return 'WH8(ctx->eax, get_lahf16(ctx));'
    if m == 'sahf': return 'set_sahf16(ctx, RH8(ctx->eax));'
    if m == 'salc': return 'WL8(ctx->eax, ctx->cf ? 0xFFu : 0u);'
    if m == 'xlatb': return f'WL8(ctx->eax, MEM8(SEG_ADDR(ctx->{ins.seg_ovr or "ds"}, (uint16_t)(R16(ctx->ebx) + RL8(ctx->eax)))));'

    if m in ('add','adc','sub','sbb','and','or','xor'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_flat_ea(ops[0])}; uint32_t _r = op16_{m}{bits}(ctx, {c_op_read(ops[0], "_ea")}, {c_op_read(ops[1])}); {c_op_write(ops[0], "_r", "_ea")} }}'
        return c_op_write(ops[0], f'op16_{m}{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])})')
    if m == 'cmp':
        return f'op16_sub{ops[0].size*8}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])});'
    if m == 'test':
        return f'op16_and{ops[0].size*8}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])});'
    if m in ('inc','dec','neg'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_flat_ea(ops[0])}; uint32_t _r = op16_{m}{bits}(ctx, {c_op_read(ops[0], "_ea")}); {c_op_write(ops[0], "_r", "_ea")} }}'
        return c_op_write(ops[0], f'op16_{m}{bits}(ctx, {c_op_read(ops[0])})')
    if m == 'not':
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_flat_ea(ops[0])}; {c_op_write(ops[0], "~" + c_op_read(ops[0], "_ea"), "_ea")} }}'
        return c_op_write(ops[0], f'~({c_op_read(ops[0])})')

    if m in ('shl','shr','sar','rol','ror','rcl','rcr'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_flat_ea(ops[0])}; uint32_t _r = op16_{m}{bits}(ctx, {c_op_read(ops[0], "_ea")}, {c_op_read(ops[1])}); {c_op_write(ops[0], "_r", "_ea")} }}'
        return c_op_write(ops[0], f'op16_{m}{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])})')
    if m in ('shld','shrd'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_flat_ea(ops[0])}; uint32_t _r = op16_{m}{bits}(ctx, {c_op_read(ops[0], "_ea")}, {c_op_read(ops[1])}, {c_op_read(ops[2])}); {c_op_write(ops[0], "_r", "_ea")} }}'
        return c_op_write(ops[0], f'op16_{m}{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])}, {c_op_read(ops[2])})')
    if m in ('bt','bts','btr','btc'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'op16_{m}_mem{bits}(ctx, {c_flat_ea(ops[0])}, {c_op_read(ops[1])});'
        return c_op_write(ops[0], f'op16_{m}_reg{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])})')
    if m in ('bsf','bsr'):
        bits = ops[0].size * 8
        return f'{{ uint32_t _r = op16_{m}{bits}(ctx, {c_op_read(ops[1])}); if (!ctx->zf) {{ {c_op_write(ops[0], "_r")} }} }}'
    if m in ('mul','imul1','div','idiv'):
        return f'op16_{m}{ops[0].size*8}(ctx, {c_op_read(ops[0])});'
    if m == 'imul':
        bits = ops[0].size * 8
        if len(ops) == 2: return c_op_write(ops[0], f'op16_imul2_{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])})')
        return c_op_write(ops[0], f'op16_imul2_{bits}(ctx, {c_op_read(ops[1])}, {c_op_read(ops[2])})')
    if m in ('daa','das','aaa','aas'): return f'op16_{m}(ctx);'
    if m in ('aam','aad'): return f'op16_{m}(ctx, 0x{ops[0].imm:X}u);'

    if m in ('movsb','movsw','movsd','stosb','stosw','stosd','lodsb','lodsw','lodsd','cmpsb','cmpsw','cmpsd','scasb','scasw','scasd'):
        sreg = f'ctx->{ins.seg_ovr}' if ins.seg_ovr else 'ctx->ds'
        pfx = 'op16_a32_' if ins.addr32 else 'op16_'
        if ins.rep: return f'{pfx}{ins.rep}_{m}(ctx, {sreg});'
        return f'{pfx}{m}(ctx, {sreg});'

    if m.startswith('set') and m[3:] in CC_EXPR:
        return c_op_write(ops[0], f'({CC_EXPR[m[3:]]} ? 1u : 0u)')

    if m == 'jmp':
        op0 = ops[0]
        if op0.kind == 'rel': return emit_near_jmp(op0.imm)
        if (seg, off) in switch_tables:
            cases = ' '.join(f'case 0x{tv:04X}u: {emit_near_jmp(tv)}' for tv in sorted(set(switch_tables[(seg, off)])))
            return f'{{ uint16_t _jt = {c_op_read(op0)}; switch (_jt) {{ {cases} default: recomp16_call(ctx, ctx->cs, _jt); return; }} }}'
        return f'{{ uint16_t _jt = {c_op_read(op0)}; recomp16_call(ctx, ctx->cs, _jt); return; }}'

    if m == 'jmpf':
        op0 = ops[0]
        if op0.kind == 'far':
            if op0.far_seg == THUNK_SEL:
                return f'win16_thunk(ctx, {op0.far_off // 4}u); return;'
            tseg = op0.far_seg >> 3
            if (tseg, op0.far_off) in entry_set:
                return f'ctx->cs = 0x{op0.far_seg:04X}u; fn16_{tseg:02d}_{op0.far_off:04X}(ctx); return;'
            return f'ctx->cs = 0x{op0.far_seg:04X}u; recomp16_call(ctx, 0x{op0.far_seg:04X}u, 0x{op0.far_off:04X}u); return;'
        return f'{{ uint32_t _ea = {c_flat_ea(op0)}; uint16_t _io = MEM16(_ea); uint16_t _is = MEM16(_ea + 2u); ctx->cs = _is; recomp16_call(ctx, _is, _io); return; }}'

    if m == 'call':
        op0 = ops[0]
        if op0.kind == 'rel':
            if (seg, op0.imm) in entry_set:
                return f'PUSH16_16(ctx, 0x{noff:04X}u); fn16_{seg:02d}_{op0.imm:04X}(ctx);'
            return f'PUSH16_16(ctx, 0x{noff:04X}u); recomp16_call(ctx, ctx->cs, 0x{op0.imm:04X}u);'
        return f'{{ uint16_t _ct = {c_op_read(op0)}; PUSH16_16(ctx, 0x{noff:04X}u); recomp16_call(ctx, ctx->cs, _ct); }}'

    if m == 'callf':
        op0 = ops[0]
        if op0.kind == 'far':
            if op0.far_seg == THUNK_SEL:
                return f'PUSH16_16(ctx, ctx->cs); PUSH16_16(ctx, 0x{noff:04X}u); win16_thunk(ctx, {op0.far_off // 4}u);'
            tseg = op0.far_seg >> 3
            if (tseg, op0.far_off) in setjmp_targets:
                return f'{{ uint16_t _joff = POP16_16(ctx); uint16_t _jseg = POP16_16(ctx); jmp_buf* _hjb = host16_setjmp_prepare(ctx, _jseg, _joff, ctx->cs, 0x{noff:04X}u); int _lj = setjmp(*_hjb); if (_lj == 0) {{ W16(ctx->eax, 0); }} else {{ host16_longjmp_restore(ctx, _jseg, _joff, _lj); }} }}'
            if (tseg, op0.far_off) in longjmp_targets:
                return f'PUSH16_16(ctx, ctx->cs); PUSH16_16(ctx, 0x{noff:04X}u); host16_longjmp_exec(ctx);'
            if (tseg, op0.far_off) in entry_set:
                return f'PUSH16_16(ctx, ctx->cs); PUSH16_16(ctx, 0x{noff:04X}u); ctx->cs = 0x{op0.far_seg:04X}u; fn16_{tseg:02d}_{op0.far_off:04X}(ctx);'
            return f'PUSH16_16(ctx, ctx->cs); PUSH16_16(ctx, 0x{noff:04X}u); ctx->cs = 0x{op0.far_seg:04X}u; recomp16_call(ctx, 0x{op0.far_seg:04X}u, 0x{op0.far_off:04X}u);'
        return f'{{ uint32_t _ea = {c_flat_ea(op0)}; uint16_t _io = MEM16(_ea); uint16_t _is = MEM16(_ea + 2u); PUSH16_16(ctx, ctx->cs); PUSH16_16(ctx, 0x{noff:04X}u); ctx->cs = _is; recomp16_call(ctx, _is, _io); }}'

    if m == 'ret':
        imm = ops[0].imm if ops else 0
        if imm == 0: return 'ctx->ip = POP16_16(ctx); return;'
        return f'ctx->ip = POP16_16(ctx); W16(ctx->esp, R16(ctx->esp) + 0x{imm:X}u); return;'
    if m == 'retf':
        imm = ops[0].imm if ops else 0
        if imm == 0: return 'ctx->ip = POP16_16(ctx); ctx->cs = POP16_16(ctx); return;'
        return f'ctx->ip = POP16_16(ctx); ctx->cs = POP16_16(ctx); W16(ctx->esp, R16(ctx->esp) + 0x{imm:X}u); return;'

    if m == 'jcxz':   return f'if (R16(ctx->ecx) == 0) {{ {emit_near_jmp(ops[0].imm)} }}'
    if m == 'loop':   return f'{{ uint16_t _c = R16(ctx->ecx) - 1u; W16(ctx->ecx, _c); if (_c != 0) {{ {emit_near_jmp(ops[0].imm)} }} }}'
    if m == 'loope':  return f'{{ uint16_t _c = R16(ctx->ecx) - 1u; W16(ctx->ecx, _c); if (_c != 0 && ctx->zf) {{ {emit_near_jmp(ops[0].imm)} }} }}'
    if m == 'loopne': return f'{{ uint16_t _c = R16(ctx->ecx) - 1u; W16(ctx->ecx, _c); if (_c != 0 && !ctx->zf) {{ {emit_near_jmp(ops[0].imm)} }} }}'
    if m.startswith('j') and m[1:] in CC_EXPR:
        return f'if ({CC_EXPR[m[1:]]}) {{ {emit_near_jmp(ops[0].imm)} }}'

    if m == 'int':
        return f'win16_int(ctx, 0x{ops[0].imm:02X}u);'
    if m in ('int3', 'iret'):
        return f'recomp16_trap(ctx, 0x{seg:02X}u, 0x{off:04X}u); return;'

    if m.startswith('f'):
        if len(ops) == 0: return f'fpu16_{m}(ctx);'
        if ops[0].kind == 'mem': return f'fpu16_{m}(ctx, {c_flat_ea(ops[0])});'
        if ops[0].kind == 'st': return f'fpu16_{m}(ctx, {ops[0].reg});'

    raise ValueError(f'Unhandled 16-bit mnem {m} at seg {seg}:0x{off:04X}')


def main():
    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), '..'))
    ap = argparse.ArgumentParser(description='Static Win16 NE -> C Recompiler for Smart Games Win16 Titles (SG1, Word Puzzles, StrataJams)')
    ap.add_argument('--game', '-g', default='auto', choices=['auto', 'sg1', 'sgwp', 'sgsj'],
                    help='Target Win16 game (sg1, sgwp, sgsj, or auto-detect from --input)')
    ap.add_argument('--input', '-i', default=None,
                    help='Path to game EXE (SGC1.EXE / SGWP1.EXE / SGSJ.EXE) or a folder containing the dump')
    ap.add_argument('--out', '-o', default=None,
                    help='Output directory for generated C files (default: src/generated/<game>)')
    ap.add_argument('--icon-out', default=None,
                    help='Path to write extracted original game icon (.ico)')
    args = ap.parse_args()

    game = args.game
    exe_path = None

    if args.input:
        if os.path.isfile(args.input):
            exe_path = args.input
            if game == 'auto':
                bn = os.path.basename(exe_path).lower()
                if bn == 'sgwp1.exe': game = 'sgwp'
                elif bn == 'sgsj.exe': game = 'sgsj'
                else: game = 'sg1'
        elif os.path.isdir(args.input):
            if game == 'auto':
                for gid, (exen, _, _, _) in GAME_META.items():
                    hit = find_file_ci(args.input, exen)
                    if hit:
                        game = gid
                        exe_path = hit
                        break
            else:
                exe_path = find_file_ci(args.input, GAME_META[game][0])
        if not exe_path or not os.path.isfile(exe_path):
            sys.exit(f'ERROR: Could not find Win16 game EXE in {args.input!r}')
    else:
        if game == 'auto':
            game = 'sg1'
        exen = GAME_META[game][0]
        default_dirs = {
            'sg1':  [os.path.join(repo_root, 'SmartGames - Puzzle Challenge'), os.path.join(repo_root, 'dumps', 'sg1')],
            'sgwp': [os.path.join(repo_root, 'SGWordPuzzles'), os.path.join(repo_root, 'dumps', 'sgwp')],
            'sgsj': [os.path.join(repo_root, 'SGStratajams'), os.path.join(repo_root, 'dumps', 'sgsj')],
        }[game]
        for cand in default_dirs:
            if os.path.isdir(cand):
                found = find_file_ci(cand, exen)
                if found:
                    exe_path = found
                    break
        if not exe_path:
            sys.exit(f'ERROR: {exen} not found. Pass --input <path-to-{game}-dump>.')

    gen_dir = args.out or os.path.join(repo_root, 'src', 'generated', game)
    ico_out = args.icon_out or os.path.join(repo_root, 'build', f'{game}.ico')
    os.makedirs(gen_dir, exist_ok=True)

    ne = NEModule(exe_path)
    sha = hashlib.sha256(ne.raw).hexdigest()
    expected_sha = VERIFIED_SHA256.get(game, '')
    if sha == expected_sha:
        print(f'[{game}] Verified {os.path.basename(exe_path)} (SHA-256 matches known US retail build)')
    else:
        print(f'[{game}] WARNING: {os.path.basename(exe_path)} SHA-256 ({sha}) differs from verified build ({expected_sha}); continuing...')

    if ico_out:
        if extract_sg1_icon(ne.raw, ico_out):
            print(f'[{game}] Extracted original icon -> {ico_out}')

    insns, functions, switch_tables = analyze_ne(ne)
    entry_set = set(functions.keys())

    # Dynamically detect Borland 16-bit setjmp/longjmp wrappers (calling KERNEL!55 Catch / KERNEL!56 Throw)
    catch_tids = {tid for tid, m, s in ne.thunk_list if m == 'KERNEL' and s == 55}
    throw_tids = {tid for tid, m, s in ne.thunk_list if m == 'KERNEL' and s == 56}
    setjmp_targets = set()
    longjmp_targets = set()
    for fe, foffs in functions.items():
        if fe[0] != 1:
            continue
        for o in foffs:
            ins = insns[(1, o)]
            if ins.mnem in ('callf', 'jmpf') and ins.ops and ins.ops[0].kind == 'far' and ins.ops[0].far_seg == THUNK_SEL:
                tid = ins.ops[0].far_off // 4
                if tid in catch_tids:
                    setjmp_targets.add(fe)
                elif tid in throw_tids:
                    longjmp_targets.add(fe)
    # Only keep the primary longjmp wrapper (earliest offset in Seg 1 that jumps/calls Throw;
    # avoid internal tail entrypoints if Borland split one)
    if len(longjmp_targets) > 1:
        longjmp_targets = {min(longjmp_targets)}
    print(f'[{game}] Detected Borland 16-bit setjmp={sorted(setjmp_targets)} longjmp={sorted(longjmp_targets)}')

    # Emit recomp16_funcs.h
    with open(os.path.join(gen_dir, 'recomp16_funcs.h'), 'w') as hf:
        hf.write('#pragma once\n#include "../../runtime16/cpu16.h"\n\n')
        for s, o in sorted(entry_set):
            hf.write(f'void fn16_{s:02d}_{o:04X}(Cpu16Ctx* ctx);\n')

    # Emit one C file per code segment (1..26)
    by_seg = defaultdict(list)
    for fe in sorted(entry_set):
        by_seg[fe[0]].append(fe)

    for seg in sorted(by_seg.keys()):
        with open(os.path.join(gen_dir, f'recomp16_seg{seg:02d}.c'), 'w') as cf:
            cf.write(f'/* Auto-generated 16-bit NE recomp of SGC1.EXE Segment {seg} */\n')
            cf.write('#include "recomp16_funcs.h"\n\n')
            for fe in by_seg[seg]:
                offs = sorted(functions[fe])
                offs_set = functions[fe]
                needed = set()
                for idx_o, o in enumerate(offs):
                    ins = insns[(seg, o)]
                    if ins.mnem == 'jmp' and ins.ops:
                        if ins.ops[0].kind == 'rel' and ins.ops[0].imm in offs_set:
                            needed.add(ins.ops[0].imm)
                        elif (seg, o) in switch_tables:
                            for tv in switch_tables[(seg, o)]:
                                if tv in offs_set: needed.add(tv)
                    elif (ins.mnem.startswith('j') or ins.mnem.startswith('loop')) and ins.ops and ins.ops[0].kind == 'rel':
                        if ins.ops[0].imm in offs_set: needed.add(ins.ops[0].imm)
                    if ins.mnem not in ('jmp', 'jmpf', 'ret', 'retf', 'iret', 'int3'):
                        no = (o + ins.length) & 0xFFFF
                        nxt = offs[idx_o + 1] if idx_o + 1 < len(offs) else None
                        if no != nxt and no in offs_set: needed.add(no)

                body_lines = []
                for idx_o, o in enumerate(offs):
                    ins = insns[(seg, o)]
                    if o in needed: body_lines.append(f'L_{o:04X}:')
                    stmt = emit_insn16(ins, offs_set, entry_set, switch_tables, setjmp_targets, longjmp_targets)
                    if stmt: body_lines.append(f'    {stmt}')
                    if ins.mnem not in ('jmp', 'jmpf', 'ret', 'retf', 'iret', 'int3'):
                        no = (o + ins.length) & 0xFFFF
                        nxt = offs[idx_o + 1] if idx_o + 1 < len(offs) else None
                        if no != nxt:
                            if no in offs_set: body_lines.append(f'    goto L_{no:04X};')
                            elif (seg, no) in entry_set: body_lines.append(f'    fn16_{seg:02d}_{no:04X}(ctx); return;')
                            else: body_lines.append(f'    recomp16_call(ctx, ctx->cs, 0x{no:04X}u); return;')
                body_str = '\n'.join(body_lines)
                is_draw_char = ('0x406u' in body_str and '0x206u' in body_str and 'W_MEM8(SEG_ADDR(ctx->es' in body_str)
                if is_draw_char:
                    cf.write('extern int  display_hires_glyph_begin(int x, int y, int w, int h, uint8_t ch, uint8_t color_idx);\n')
                    cf.write('extern void display_hires_glyph_end(int token);\n')
                    cf.write(f'static void fn16_{seg:02d}_{fe[1]:04X}_impl(Cpu16Ctx* ctx) {{\n')
                    cf.write(body_str + '\n}\n\n')
                    cf.write(f'void fn16_{seg:02d}_{fe[1]:04X}(Cpu16Ctx* ctx) {{\n')
                    cf.write('    uint16_t _sp = R16(ctx->esp);\n')
                    cf.write('    int16_t  _gx = (int16_t)MEM16(SEG_ADDR(ctx->ss, (uint16_t)(_sp + 4u)));\n')
                    cf.write('    int16_t  _gy = (int16_t)MEM16(SEG_ADDR(ctx->ss, (uint16_t)(_sp + 6u)));\n')
                    cf.write('    uint8_t  _ch = MEM8(SEG_ADDR(ctx->ss, (uint16_t)(_sp + 8u)));\n')
                    cf.write('    uint16_t _fo = MEM16(SEG_ADDR(ctx->ss, (uint16_t)(_sp + 10u)));\n')
                    cf.write('    uint16_t _fs = MEM16(SEG_ADDR(ctx->ss, (uint16_t)(_sp + 12u)));\n')
                    cf.write('    uint8_t  _co = MEM8(SEG_ADDR(ctx->ss, (uint16_t)(_sp + 14u)));\n')
                    cf.write('    int _tok = -1;\n')
                    cf.write('    if (_fs) {\n')
                    cf.write('        uint32_t _fl = SEG_ADDR(_fs, _fo);\n')
                    cf.write('        int _gw = (int)MEM16(_fl + 6u + (uint32_t)_ch * 2u);\n')
                    cf.write('        int _gh = (int)MEM16(_fl + 4u);\n')
                    cf.write('        _tok = display_hires_glyph_begin(_gx, _gy, _gw, _gh, _ch, _co);\n')
                    cf.write('    }\n')
                    cf.write(f'    fn16_{seg:02d}_{fe[1]:04X}_impl(ctx);\n')
                    cf.write('    display_hires_glyph_end(_tok);\n')
                    cf.write('}\n\n')
                else:
                    cf.write(f'void fn16_{seg:02d}_{fe[1]:04X}(Cpu16Ctx* ctx) {{\n')
                    cf.write(body_str + '\n}\n\n')

    # Emit tables & relocated segment images
    with open(os.path.join(gen_dir, 'recomp16_tables.c'), 'w') as tf:
        tf.write('#include "recomp16_funcs.h"\n\n')
        sorted_fe = sorted(entry_set)
        tf.write(f'const Recomp16FuncEntry g_recomp16_funcs[{len(sorted_fe)}] = {{\n')
        for s, o in sorted_fe:
            key = ((s << 3) << 16) | o
            tf.write(f'    {{ 0x{key:08X}u, fn16_{s:02d}_{o:04X} }},\n')
        tf.write('};\n')
        tf.write(f'const uint32_t g_recomp16_func_count = {len(sorted_fe)}u;\n\n')

        tf.write(f'const Win16ThunkEntry g_win16_thunks[{len(ne.thunk_list)}] = {{\n')
        for tid, mname, sym in ne.thunk_list:
            ord_v = sym if isinstance(sym, int) else 0
            nm_s = sym if isinstance(sym, str) else ''
            tf.write(f'    {{ {tid}u, "{mname}", {ord_v}u, "{nm_s}" }},\n')
        tf.write('};\n')
        tf.write(f'const uint32_t g_win16_thunk_count = {len(ne.thunk_list)}u;\n\n')

        # Segment images (all 27 segments)
        blob = bytearray()
        segs_meta = []
        for idx in range(1, ne.cseg + 1):
            info = ne.seg_info[idx]
            data_bytes = ne.segs[idx][:info['len']]
            off_in_blob = len(blob)
            blob.extend(data_bytes)
            segs_meta.append((idx, info['sel'], 1 if info['is_data'] else 0, info['len'], info['alloc_sz'], off_in_blob))

        tf.write(f'const uint8_t g_ne_blob[{len(blob)}] = {{\n')
        for off in range(0, len(blob), 24):
            tf.write('    ' + ','.join(str(b) for b in blob[off:off+24]) + ',\n')
        tf.write('};\n\n')

        tf.write(f'const NESegmentInfo g_ne_segments[{len(segs_meta)}] = {{\n')
        for idx, sel, isd, ln, asz, boff in segs_meta:
            tf.write(f'    {{ {idx}u, 0x{sel:04X}u, {isd}u, 0x{ln:04X}u, 0x{asz:05X}u, 0x{boff:08X}u }},\n')
        tf.write('};\n')
        tf.write(f'const uint32_t g_ne_segment_count = {len(segs_meta)}u;\n')
        tf.write(f'const uint16_t g_ne_entry_cs = 0x{(ne.entry_cs << 3):04X}u;\n')
        tf.write(f'const uint16_t g_ne_entry_ip = 0x{ne.entry_ip:04X}u;\n')
        tf.write(f'const uint16_t g_ne_auto_ds  = 0x{(ne.auto_ds << 3):04X}u;\n\n')

        # Embed SGC1.EXE's RT_DIALOG (0x8005) and BIN manifest (0xFF01) resources
        # so SmartGamesPC1.exe NEVER needs SGC1.EXE on disk (only SGC1D1.DLL)!
        raw = ne.raw
        ne_off = struct.unpack_from('<H', raw, 0x3C)[0]
        res_off = ne_off + struct.unpack_from('<H', raw, ne_off + 0x24)[0]
        rshift = struct.unpack_from('<H', raw, res_off)[0]
        rpos = res_off + 2
        emb_raws = {}   # (type_id15, res_id15) -> bytes
        nt_bytes = b''
        while True:
            rt_id, rcnt = struct.unpack_from('<HH', raw, rpos)
            if rt_id == 0: break
            rpos += 8
            for _ in range(rcnt):
                roff, rlen, _, rid = struct.unpack_from('<HHHH', raw, rpos)
                rpos += 12
                chunk = raw[(roff << rshift):(roff << rshift) + (rlen << rshift)]
                if rt_id in (0x8005, 0xFF01):
                    emb_raws[(rt_id & 0x7FFF, rid & 0x7FFF)] = chunk
                elif rt_id == 0x800F:
                    nt_bytes = chunk
        res_names = {}
        np = 0
        while np + 7 <= len(nt_bytes):
            rl = struct.unpack_from('<H', nt_bytes, np)[0]
            if rl < 8 or np + rl > len(nt_bytes): break
            rt, ri = struct.unpack_from('<HH', nt_bytes, np + 2)
            nm = nt_bytes[np + 7:np + rl].split(b'\x00')[0].decode('latin1')
            res_names[(rt & 0x7FFF, ri & 0x7FFF)] = nm
            np += rl
        res_blob = bytearray()
        res_meta = []
        for (tid, rid), chunk in sorted(emb_raws.items()):
            doff = len(res_blob)
            res_blob.extend(chunk)
            res_meta.append((tid, rid, res_names.get((tid, rid), ''), doff, len(chunk)))
        tf.write(f'const uint8_t g_sg1_res_blob[{max(1, len(res_blob))}] = {{\n')
        for off in range(0, len(res_blob), 24):
            tf.write('    ' + ','.join(str(b) for b in res_blob[off:off+24]) + ',\n')
        tf.write('};\n')
        tf.write(f'const EmbeddedRes16 g_sg1_res[{max(1, len(res_meta))}] = {{\n')
        for tid, rid, nm, doff, dlen in res_meta:
            tf.write(f'    {{ 0x{tid:04X}u, {rid}u, "{nm}", 0x{doff:08X}u, {dlen}u }},\n')
        tf.write('};\n')
        tf.write(f'const uint32_t g_sg1_res_count = {len(res_meta)}u;\n\n')
        _, ini_name, udir_name, def_rel = GAME_META[game]
        def_rel_c = def_rel.replace('\\', '\\\\')
        tf.write(f'const char* g_sg16_game_id = "{game}";\n')
        tf.write(f'const char* g_sg16_ini_name = "{ini_name}";\n')
        tf.write(f'const char* g_sg16_user_dir_name = "{udir_name}";\n')
        tf.write(f'const char* g_sg16_default_data_rel = "{def_rel_c}";\n')

    print(f'[{game}] 16-bit NE recompilation generation complete!')


if __name__ == '__main__':
    main()
