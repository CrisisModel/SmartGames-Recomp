#!/usr/bin/env python3
"""
Static x86-32 PE -> C Recompiler for Smart Games Puzzle Challenge 2.
Loads Sgpc2.exe, DMAWIN.DLL, SG.DLL, and all 20 *.PDL puzzle DLLs,
applies PE base relocations into a single flat 32-bit guest address space,
performs recursive-descent x86-32 disassembly (guided by exports, entry points,
and .reloc switch-table/function-pointer entries), and emits portable C source
files compiled natively for 64-bit modern Windows.
"""

import os
import sys
import glob
import struct
import hashlib
import argparse
from collections import defaultdict, deque

VERIFIED_SHA256 = {
    'sg2': '2bfe12888fbd7a42511bbb199c73eb75e5749a646f9bb6cb1285b102cc2bca53',
    'sg3': '278c282f7d82bb89702961de656b038fc36f98e877874603ae18034e9028fcf1',
}


def find_file_ci(root_dir, target_name):
    """Case-insensitively find target_name anywhere under root_dir."""
    tlow = target_name.lower()
    for dirpath, _, filenames in os.walk(root_dir):
        for fn in filenames:
            if fn.lower() == tlow:
                return os.path.join(dirpath, fn)
    return None


def find_all_ext_ci(root_dir, ext):
    """Case-insensitively find all files with extension ext under root_dir (deduped by lowercase basename)."""
    ext_low = ext.lower()
    found = {}
    for dirpath, _, filenames in os.walk(root_dir):
        for fn in filenames:
            if fn.lower().endswith(ext_low):
                key = fn.lower()
                if key not in found:
                    found[key] = os.path.join(dirpath, fn)
    return [found[k] for k in sorted(found)]

# ---------------------------------------------------------------------------
# Guest Memory Layout (128 MB flat address space)
# ---------------------------------------------------------------------------
GUEST_MEM_SIZE = 256 * 1024 * 1024  # 256 MB
HEAP_BASE      = 0x04000000
HEAP_SIZE      = 0x0B800000         # 184 MB heap
STACK_BASE     = 0x0FC00000
STACK_SIZE     = 0x003E0000         # ~3.8 MB stack
STACK_TOP      = STACK_BASE + STACK_SIZE
TIB_BASE       = 0x0FFF0000         # fs: base (4 KB)
THUNK_BASE     = 0x0FFF1000         # Win32 import thunks (4 bytes each)

# ---------------------------------------------------------------------------
# PE32 Loader
# ---------------------------------------------------------------------------
class PEModule:
    def __init__(self, path, target_base):
        self.path = path
        self.filename = os.path.basename(path)
        self.name_lower = self.filename.lower()
        self.cname = os.path.splitext(self.filename)[0].lower()
        self.raw = open(path, 'rb').read()
        self.target_base = target_base

        pe = struct.unpack_from('<I', self.raw, 0x3c)[0]
        assert self.raw[pe:pe+4] == b'PE\x00\x00'
        self.machine, nsec = struct.unpack_from('<HH', self.raw, pe + 4)
        assert self.machine == 0x014c
        opt_sz = struct.unpack_from('<H', self.raw, pe + 20)[0]
        opt_off = pe + 24

        self.entry_rva = struct.unpack_from('<I', self.raw, opt_off + 16)[0]
        self.orig_base = struct.unpack_from('<I', self.raw, opt_off + 28)[0]
        self.size_of_image = struct.unpack_from('<I', self.raw, opt_off + 56)[0]
        self.size_of_headers = struct.unpack_from('<I', self.raw, opt_off + 60)[0]

        self.dirs = []
        for i in range(16):
            self.dirs.append(struct.unpack_from('<II', self.raw, opt_off + 96 + i * 8))

        sec_off = opt_off + opt_sz
        self.sections = []
        self.code_sec = None
        for i in range(nsec):
            s = sec_off + i * 40
            sname = self.raw[s:s+8].rstrip(b'\x00').decode('latin1')
            vsize, vaddr, rsize, rptr, _, _, _, _, chars = struct.unpack_from('<IIIIIIHHI', self.raw, s + 8)
            sec = {
                'name': sname,
                'vaddr': vaddr,
                'vsize': vsize,
                'rptr': rptr,
                'rsize': rsize,
                'chars': chars,
            }
            self.sections.append(sec)
            if sname in ('CODE', '.text') and self.code_sec is None:
                self.code_sec = sec

        # Build virtual image
        self.image = bytearray(self.size_of_image)
        hdr_copy = min(self.size_of_headers, len(self.raw), self.size_of_image)
        self.image[0:hdr_copy] = self.raw[0:hdr_copy]
        for sec in self.sections:
            if sec['rsize'] > 0 and sec['rptr'] > 0:
                n = min(sec['rsize'], self.size_of_image - sec['vaddr'], len(self.raw) - sec['rptr'])
                if n > 0:
                    self.image[sec['vaddr']:sec['vaddr']+n] = self.raw[sec['rptr']:sec['rptr']+n]

        # Parse relocations BEFORE applying delta
        self.relocs = []  # list of (rva, orig_target_va, new_target_va)
        self.reloc_set = set()
        delta = (self.target_base - self.orig_base) & 0xFFFFFFFF
        reloc_rva, reloc_sz = self.dirs[5]
        if reloc_rva and reloc_sz:
            pos = reloc_rva
            end = reloc_rva + reloc_sz
            while pos < end:
                page_rva, blk_sz = struct.unpack_from('<II', self.image, pos)
                if blk_sz == 0:
                    break
                n = (blk_sz - 8) // 2
                for k in range(n):
                    ent = struct.unpack_from('<H', self.image, pos + 8 + k * 2)[0]
                    rtype = ent >> 12
                    roff = ent & 0xFFF
                    if rtype == 3:  # IMAGE_REL_BASED_HIGHLOW
                        rva = page_rva + roff
                        orig_val = struct.unpack_from('<I', self.image, rva)[0]
                        new_val = (orig_val + delta) & 0xFFFFFFFF
                        struct.pack_into('<I', self.image, rva, new_val)
                        self.relocs.append((self.target_base + rva, orig_val, new_val))
                        self.reloc_set.add(self.target_base + rva)
                pos += blk_sz

        # Parse exports
        self.exports = {}       # name -> va
        self.exports_by_ord = {} # ord -> (name, va)
        exp_rva, exp_sz = self.dirs[0]
        if exp_rva:
            _, _, _, _, base, nfuncs, nnames, funcs_rva, names_rva, ords_rva = struct.unpack_from('<IIIIIIIIII', self.image, exp_rva)
            for i in range(nnames):
                nrva = struct.unpack_from('<I', self.image, names_rva + i * 4)[0]
                ord_idx = struct.unpack_from('<H', self.image, ords_rva + i * 2)[0]
                frva = struct.unpack_from('<I', self.image, funcs_rva + ord_idx * 4)[0]
                name = self.read_cstr_rva(nrva)
                va = self.target_base + frva
                self.exports[name] = va
                self.exports_by_ord[ord_idx + base] = (name, va)

        # Parse imports (store IAT VA -> (dll_lower, func_name_or_ord))
        self.imports = {}  # iat_va -> (dll_lower, func_name)
        imp_rva, imp_sz = self.dirs[1]
        if imp_rva:
            pos = imp_rva
            while True:
                oft, ts, fwd, name_rva, ft = struct.unpack_from('<IIIII', self.image, pos)
                if oft == 0 and name_rva == 0 and ft == 0:
                    break
                dll_name = self.read_cstr_rva(name_rva).lower()
                src_rva = oft if oft else ft
                dst_rva = ft
                while True:
                    val = struct.unpack_from('<I', self.image, src_rva)[0]
                    if val == 0:
                        break
                    if val & 0x80000000:
                        fname = f'ord#{val & 0xFFFF}'
                    else:
                        fname = self.read_cstr_rva(val + 2)
                    self.imports[self.target_base + dst_rva] = (dll_name, fname)
                    src_rva += 4
                    dst_rva += 4
                pos += 20

        self.code_lo = self.target_base + self.code_sec['vaddr']
        # Use rsize if non-zero (actual initialized bytes in CODE)
        self.code_hi = self.code_lo + max(self.code_sec['vsize'], self.code_sec['rsize'])
        self.entry_va = self.target_base + self.entry_rva

    def read_cstr_rva(self, rva):
        end = self.image.find(b'\x00', rva)
        return self.image[rva:end].decode('latin1', errors='replace')

    def read_u8(self, va):
        return self.image[va - self.target_base]

    def read_u16(self, va):
        return struct.unpack_from('<H', self.image, va - self.target_base)[0]

    def read_u32(self, va):
        return struct.unpack_from('<I', self.image, va - self.target_base)[0]

    def write_u32(self, va, val):
        struct.pack_into('<I', self.image, va - self.target_base, val & 0xFFFFFFFF)

    def in_code(self, va):
        return self.code_lo <= va < self.code_hi


# ---------------------------------------------------------------------------
# x86-32 Decoder
# ---------------------------------------------------------------------------
REG32 = ['eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi']
REG16 = ['ax', 'cx', 'dx', 'bx', 'sp', 'bp', 'si', 'di']
REG8  = ['al', 'cl', 'dl', 'bl', 'ah', 'ch', 'dh', 'bh']
CC_NAMES = ['o', 'no', 'b', 'ae', 'e', 'ne', 'be', 'a', 's', 'ns', 'p', 'np', 'l', 'ge', 'le', 'g']

class Operand:
    __slots__ = ('kind', 'size', 'reg', 'base', 'index', 'scale', 'disp', 'imm', 'seg', 'addr16')
    def __init__(self, kind, size=4, reg=None, base=None, index=None, scale=1, disp=0, imm=0, seg=None, addr16=False):
        self.kind = kind      # 'reg', 'mem', 'imm', 'rel', 'st'
        self.size = size      # 1, 2, 4, 8, 10
        self.reg = reg
        self.base = base
        self.index = index
        self.scale = scale
        self.disp = disp
        self.imm = imm
        self.seg = seg
        self.addr16 = addr16

class Insn:
    __slots__ = ('addr', 'length', 'mnem', 'ops', 'rep', 'op_size', 'addr_size', 'seg', 'raw')
    def __init__(self, addr, length, mnem, ops, rep=None, op_size=4, addr_size=4, seg=None, raw=b''):
        self.addr = addr
        self.length = length
        self.mnem = mnem
        self.ops = ops
        self.rep = rep
        self.op_size = op_size
        self.addr_size = addr_size
        self.seg = seg
        self.raw = raw


class X86Decoder:
    def __init__(self, mod):
        self.mod = mod
        self.img = mod.image
        self.base = mod.target_base

    def u8(self, p):
        return self.img[p]
    def s8(self, p):
        return struct.unpack_from('<b', self.img, p)[0]
    def u16(self, p):
        return struct.unpack_from('<H', self.img, p)[0]
    def s16(self, p):
        return struct.unpack_from('<h', self.img, p)[0]
    def u32(self, p):
        return struct.unpack_from('<I', self.img, p)[0]
    def s32(self, p):
        return struct.unpack_from('<i', self.img, p)[0]

    def decode_modrm(self, p, rm_size, seg, addr16):
        modrm = self.u8(p)
        p += 1
        mod = (modrm >> 6) & 3
        reg = (modrm >> 3) & 7
        rm = modrm & 7
        if mod == 3:
            return p, reg, Operand('reg', rm_size, reg=rm)

        if addr16:
            # 16-bit addressing (used by Borland for `addr16 mov edx, fs:[4]` etc.)
            if mod == 0 and rm == 6:
                disp = self.u16(p); p += 2
                return p, reg, Operand('mem', rm_size, disp=disp, seg=seg, addr16=True)
            base_map = [(3, 6), (3, 7), (5, 6), (5, 7), (6, None), (7, None), (5, None), (3, None)]
            b, idx = base_map[rm]
            disp = 0
            if mod == 1:
                disp = self.s8(p); p += 1
            elif mod == 2:
                disp = self.s16(p); p += 2
            return p, reg, Operand('mem', rm_size, base=b, index=idx, scale=1, disp=disp, seg=seg, addr16=True)

        # 32-bit addressing
        base = None
        index = None
        scale = 1
        disp = 0
        if rm == 4:
            sib = self.u8(p); p += 1
            scale = 1 << ((sib >> 6) & 3)
            s_idx = (sib >> 3) & 7
            s_base = sib & 7
            if s_idx != 4:
                index = s_idx
            if s_base == 5 and mod == 0:
                disp = self.u32(p); p += 4
            else:
                base = s_base
                if mod == 1:
                    disp = self.s8(p); p += 1
                elif mod == 2:
                    disp = self.s32(p); p += 4
        elif mod == 0 and rm == 5:
            disp = self.u32(p); p += 4
        else:
            base = rm
            if mod == 1:
                disp = self.s8(p); p += 1
            elif mod == 2:
                disp = self.s32(p); p += 4
        return p, reg, Operand('mem', rm_size, base=base, index=index, scale=scale, disp=disp, seg=seg)

    def decode(self, va):
        start_p = va - self.base
        p = start_p
        op_size = 4
        addr16 = False
        seg = None
        rep = None

        # Prefixes
        while True:
            b = self.u8(p)
            if b == 0x66:
                op_size = 2; p += 1
            elif b == 0x67:
                addr16 = True; p += 1
            elif b == 0x64:
                seg = 'fs'; p += 1
            elif b == 0x65:
                seg = 'gs'; p += 1
            elif b in (0x26, 0x2E, 0x36, 0x3E):
                # es/cs/ss/ds ignored in flat model
                p += 1
            elif b == 0xF0:
                # lock prefix (single-threaded)
                p += 1
            elif b == 0xF2:
                rep = 'repne'; p += 1
            elif b == 0xF3:
                rep = 'rep'; p += 1
            else:
                break

        op = self.u8(p); p += 1
        mnem = None
        ops = []

        def finish(m, o):
            length = p - start_p
            return Insn(va, length, m, o, rep=rep, op_size=op_size, addr_size=(2 if addr16 else 4), seg=seg, raw=bytes(self.img[start_p:p]))

        def read_imm(sz):
            nonlocal p
            if sz == 1:
                v = self.u8(p); p += 1; return v
            elif sz == 2:
                v = self.u16(p); p += 2; return v
            else:
                v = self.u32(p); p += 4; return v

        def read_simm(sz):
            nonlocal p
            if sz == 1:
                v = self.s8(p); p += 1; return v
            elif sz == 2:
                v = self.s16(p); p += 2; return v
            else:
                v = self.s32(p); p += 4; return v

        # ALU opcodes 0x00..0x3F
        alu_ops = ['add', 'or', 'adc', 'sbb', 'and', 'sub', 'xor', 'cmp']
        if op < 0x40 and (op & 7) < 6:
            alu = alu_ops[(op >> 3) & 7]
            sub = op & 7
            if sub == 0:
                p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
                return finish(alu, [rm, Operand('reg', 1, reg=reg)])
            elif sub == 1:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish(alu, [rm, Operand('reg', op_size, reg=reg)])
            elif sub == 2:
                p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
                return finish(alu, [Operand('reg', 1, reg=reg), rm])
            elif sub == 3:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish(alu, [Operand('reg', op_size, reg=reg), rm])
            elif sub == 4:
                imm = read_imm(1)
                return finish(alu, [Operand('reg', 1, reg=0), Operand('imm', 1, imm=imm)])
            elif sub == 5:
                imm = read_imm(op_size)
                return finish(alu, [Operand('reg', op_size, reg=0), Operand('imm', op_size, imm=imm)])

        if op == 0x0F:
            op2 = self.u8(p); p += 1
            if 0x80 <= op2 <= 0x8F:
                rel = read_simm(op_size)
                target = (va + (p - start_p) + rel) & 0xFFFFFFFF
                return finish('j' + CC_NAMES[op2 & 0xF], [Operand('rel', op_size, imm=target)])
            elif 0x90 <= op2 <= 0x9F:
                p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
                return finish('set' + CC_NAMES[op2 & 0xF], [rm])
            elif op2 == 0xAF:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish('imul', [Operand('reg', op_size, reg=reg), rm])
            elif op2 == 0xB6:
                p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
                return finish('movzx', [Operand('reg', op_size, reg=reg), rm])
            elif op2 == 0xB7:
                p, reg, rm = self.decode_modrm(p, 2, seg, addr16)
                return finish('movzx', [Operand('reg', op_size, reg=reg), rm])
            elif op2 == 0xBE:
                p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
                return finish('movsx', [Operand('reg', op_size, reg=reg), rm])
            elif op2 == 0xBF:
                p, reg, rm = self.decode_modrm(p, 2, seg, addr16)
                return finish('movsx', [Operand('reg', op_size, reg=reg), rm])
            elif op2 == 0xA4:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                imm = read_imm(1)
                return finish('shld', [rm, Operand('reg', op_size, reg=reg), Operand('imm', 1, imm=imm)])
            elif op2 == 0xA5:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish('shld', [rm, Operand('reg', op_size, reg=reg), Operand('reg', 1, reg=1)])
            elif op2 == 0xAC:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                imm = read_imm(1)
                return finish('shrd', [rm, Operand('reg', op_size, reg=reg), Operand('imm', 1, imm=imm)])
            elif op2 == 0xAD:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish('shrd', [rm, Operand('reg', op_size, reg=reg), Operand('reg', 1, reg=1)])
            elif op2 == 0xA3:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish('bt', [rm, Operand('reg', op_size, reg=reg)])
            elif op2 == 0xAB:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish('bts', [rm, Operand('reg', op_size, reg=reg)])
            elif op2 == 0xB3:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish('btr', [rm, Operand('reg', op_size, reg=reg)])
            elif op2 == 0xBA:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                imm = read_imm(1)
                bm = {4: 'bt', 5: 'bts', 6: 'btr', 7: 'btc'}[reg]
                return finish(bm, [rm, Operand('imm', 1, imm=imm)])
            elif op2 == 0xBC:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish('bsf', [Operand('reg', op_size, reg=reg), rm])
            elif op2 == 0xBD:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish('bsr', [Operand('reg', op_size, reg=reg), rm])
            elif op2 == 0xC1:
                p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
                return finish('xadd', [rm, Operand('reg', op_size, reg=reg)])
            elif op2 == 0xA0:
                return finish('push_fs', [])
            elif op2 == 0xA1:
                return finish('pop_fs', [])
            elif op2 == 0xA8:
                return finish('push_gs', [])
            elif op2 == 0xA9:
                return finish('pop_gs', [])
            elif op2 == 0x31:
                return finish('rdtsc', [])
            else:
                raise ValueError(f"Unsupported 0F {op2:02X} at 0x{va:08X} in {self.mod.filename}")

        if op in (0x06, 0x0E, 0x16, 0x1E):
            return finish('push_seg', [])
        if op in (0x07, 0x17, 0x1F):
            return finish('pop_seg', [])
        if op == 0x27:
            return finish('daa', [])
        if op == 0x2F:
            return finish('das', [])
        if op == 0x37:
            return finish('aaa', [])
        if op == 0x3F:
            return finish('aas', [])
        if 0x40 <= op <= 0x47:
            return finish('inc', [Operand('reg', op_size, reg=op - 0x40)])
        if 0x48 <= op <= 0x4F:
            return finish('dec', [Operand('reg', op_size, reg=op - 0x48)])
        if 0x50 <= op <= 0x57:
            return finish('push', [Operand('reg', op_size, reg=op - 0x50)])
        if 0x58 <= op <= 0x5F:
            return finish('pop', [Operand('reg', op_size, reg=op - 0x58)])
        if op == 0x60:
            return finish('pushad', [])
        if op == 0x61:
            return finish('popad', [])
        if op == 0x68:
            imm = read_imm(op_size)
            return finish('push', [Operand('imm', op_size, imm=imm)])
        if op == 0x69:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            imm = read_simm(op_size)
            return finish('imul', [Operand('reg', op_size, reg=reg), rm, Operand('imm', op_size, imm=imm)])
        if op == 0x6A:
            imm = read_simm(1) & 0xFFFFFFFF
            return finish('push', [Operand('imm', op_size, imm=imm)])
        if op == 0x6B:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            imm = read_simm(1)
            return finish('imul', [Operand('reg', op_size, reg=reg), rm, Operand('imm', op_size, imm=imm)])
        if 0x70 <= op <= 0x7F:
            rel = read_simm(1)
            target = (va + (p - start_p) + rel) & 0xFFFFFFFF
            return finish('j' + CC_NAMES[op & 0xF], [Operand('rel', 1, imm=target)])
        if op in (0x80, 0x82):
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            imm = read_imm(1)
            return finish(alu_ops[reg], [rm, Operand('imm', 1, imm=imm)])
        if op == 0x81:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            imm = read_imm(op_size)
            return finish(alu_ops[reg], [rm, Operand('imm', op_size, imm=imm)])
        if op == 0x83:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            imm = read_simm(1) & ((1 << (op_size * 8)) - 1)
            return finish(alu_ops[reg], [rm, Operand('imm', op_size, imm=imm)])
        if op == 0x84:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            return finish('test', [rm, Operand('reg', 1, reg=reg)])
        if op == 0x85:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            return finish('test', [rm, Operand('reg', op_size, reg=reg)])
        if op == 0x86:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            return finish('xchg', [rm, Operand('reg', 1, reg=reg)])
        if op == 0x87:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            return finish('xchg', [rm, Operand('reg', op_size, reg=reg)])
        if op == 0x88:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            return finish('mov', [rm, Operand('reg', 1, reg=reg)])
        if op == 0x89:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            return finish('mov', [rm, Operand('reg', op_size, reg=reg)])
        if op == 0x8A:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            return finish('mov', [Operand('reg', 1, reg=reg), rm])
        if op == 0x8B:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            return finish('mov', [Operand('reg', op_size, reg=reg), rm])
        if op == 0x8C:
            p, reg, rm = self.decode_modrm(p, 2, seg, addr16)
            return finish('mov_from_seg', [rm])
        if op == 0x8D:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            return finish('lea', [Operand('reg', op_size, reg=reg), rm])
        if op == 0x8E:
            p, reg, rm = self.decode_modrm(p, 2, seg, addr16)
            return finish('mov_to_seg', [rm])
        if op == 0x8F:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            return finish('pop', [rm])
        if op == 0x90:
            return finish('nop', [])
        if 0x91 <= op <= 0x97:
            return finish('xchg', [Operand('reg', op_size, reg=0), Operand('reg', op_size, reg=op - 0x90)])
        if op == 0x98:
            return finish('cbw' if op_size == 2 else 'cwde', [])
        if op == 0x99:
            return finish('cwd' if op_size == 2 else 'cdq', [])
        if op == 0x9B:
            return finish('wait', [])
        if op == 0x9C:
            return finish('pushfd', [])
        if op == 0x9D:
            return finish('popfd', [])
        if op == 0x9E:
            return finish('sahf', [])
        if op == 0x9F:
            return finish('lahf', [])
        if op == 0xA0:
            disp = self.u16(p) if addr16 else self.u32(p); p += (2 if addr16 else 4)
            return finish('mov', [Operand('reg', 1, reg=0), Operand('mem', 1, disp=disp, seg=seg, addr16=addr16)])
        if op == 0xA1:
            disp = self.u16(p) if addr16 else self.u32(p); p += (2 if addr16 else 4)
            return finish('mov', [Operand('reg', op_size, reg=0), Operand('mem', op_size, disp=disp, seg=seg, addr16=addr16)])
        if op == 0xA2:
            disp = self.u16(p) if addr16 else self.u32(p); p += (2 if addr16 else 4)
            return finish('mov', [Operand('mem', 1, disp=disp, seg=seg, addr16=addr16), Operand('reg', 1, reg=0)])
        if op == 0xA3:
            disp = self.u16(p) if addr16 else self.u32(p); p += (2 if addr16 else 4)
            return finish('mov', [Operand('mem', op_size, disp=disp, seg=seg, addr16=addr16), Operand('reg', op_size, reg=0)])
        if op == 0xA4:
            return finish('movsb', [])
        if op == 0xA5:
            return finish('movsw' if op_size == 2 else 'movsd', [])
        if op == 0xA6:
            return finish('cmpsb', [])
        if op == 0xA7:
            return finish('cmpsw' if op_size == 2 else 'cmpsd', [])
        if op == 0xA8:
            imm = read_imm(1)
            return finish('test', [Operand('reg', 1, reg=0), Operand('imm', 1, imm=imm)])
        if op == 0xA9:
            imm = read_imm(op_size)
            return finish('test', [Operand('reg', op_size, reg=0), Operand('imm', op_size, imm=imm)])
        if op == 0xAA:
            return finish('stosb', [])
        if op == 0xAB:
            return finish('stosw' if op_size == 2 else 'stosd', [])
        if op == 0xAC:
            return finish('lodsb', [])
        if op == 0xAD:
            return finish('lodsw' if op_size == 2 else 'lodsd', [])
        if op == 0xAE:
            return finish('scasb', [])
        if op == 0xAF:
            return finish('scasw' if op_size == 2 else 'scasd', [])
        if 0xB0 <= op <= 0xB7:
            imm = read_imm(1)
            return finish('mov', [Operand('reg', 1, reg=op - 0xB0), Operand('imm', 1, imm=imm)])
        if 0xB8 <= op <= 0xBF:
            imm = read_imm(op_size)
            return finish('mov', [Operand('reg', op_size, reg=op - 0xB8), Operand('imm', op_size, imm=imm)])

        shift_ops = ['rol', 'ror', 'rcl', 'rcr', 'shl', 'shr', 'shl', 'sar']
        if op == 0xC0:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            imm = read_imm(1)
            return finish(shift_ops[reg], [rm, Operand('imm', 1, imm=imm)])
        if op == 0xC1:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            imm = read_imm(1)
            return finish(shift_ops[reg], [rm, Operand('imm', 1, imm=imm)])
        if op == 0xC2:
            imm = read_imm(2)
            return finish('ret', [Operand('imm', 2, imm=imm)])
        if op == 0xC3:
            return finish('ret', [])
        if op == 0xC6:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            imm = read_imm(1)
            return finish('mov', [rm, Operand('imm', 1, imm=imm)])
        if op == 0xC7:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            imm = read_imm(op_size)
            return finish('mov', [rm, Operand('imm', op_size, imm=imm)])
        if op == 0xC8:
            imm1 = read_imm(2)
            imm2 = read_imm(1)
            return finish('enter', [Operand('imm', 2, imm=imm1), Operand('imm', 1, imm=imm2)])
        if op == 0xC9:
            return finish('leave', [])
        if op == 0xCC:
            return finish('int3', [])
        if op == 0xCD:
            imm = read_imm(1)
            return finish('int', [Operand('imm', 1, imm=imm)])
        if op == 0xD0:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            return finish(shift_ops[reg], [rm, Operand('imm', 1, imm=1)])
        if op == 0xD1:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            return finish(shift_ops[reg], [rm, Operand('imm', 1, imm=1)])
        if op == 0xD2:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            return finish(shift_ops[reg], [rm, Operand('reg', 1, reg=1)])
        if op == 0xD3:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            return finish(shift_ops[reg], [rm, Operand('reg', 1, reg=1)])
        if op == 0xD4:
            imm = read_imm(1)
            return finish('aam', [Operand('imm', 1, imm=imm)])
        if op == 0xD5:
            imm = read_imm(1)
            return finish('aad', [Operand('imm', 1, imm=imm)])
        if op == 0xD6:
            return finish('salc', [])
        if op == 0xD7:
            return finish('xlatb', [])

        # x87 FPU 0xD8..0xDF
        if 0xD8 <= op <= 0xDF:
            return self.decode_fpu(va, start_p, op, p, seg, addr16, finish)

        if op == 0xE0:
            rel = read_simm(1); target = (va + (p - start_p) + rel) & 0xFFFFFFFF
            return finish('loopne', [Operand('rel', 1, imm=target)])
        if op == 0xE1:
            rel = read_simm(1); target = (va + (p - start_p) + rel) & 0xFFFFFFFF
            return finish('loope', [Operand('rel', 1, imm=target)])
        if op == 0xE2:
            rel = read_simm(1); target = (va + (p - start_p) + rel) & 0xFFFFFFFF
            return finish('loop', [Operand('rel', 1, imm=target)])
        if op == 0xE3:
            rel = read_simm(1); target = (va + (p - start_p) + rel) & 0xFFFFFFFF
            return finish('jecxz', [Operand('rel', 1, imm=target)])
        if op == 0xE8:
            rel = read_simm(op_size)
            target = (va + (p - start_p) + rel) & 0xFFFFFFFF
            return finish('call', [Operand('rel', op_size, imm=target)])
        if op == 0xE9:
            rel = read_simm(op_size)
            target = (va + (p - start_p) + rel) & 0xFFFFFFFF
            return finish('jmp', [Operand('rel', op_size, imm=target)])
        if op == 0xEB:
            rel = read_simm(1)
            target = (va + (p - start_p) + rel) & 0xFFFFFFFF
            return finish('jmp', [Operand('rel', 1, imm=target)])
        if op == 0xF5:
            return finish('cmc', [])
        if op == 0xF6:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            if reg in (0, 1):
                imm = read_imm(1)
                return finish('test', [rm, Operand('imm', 1, imm=imm)])
            m = {2: 'not', 3: 'neg', 4: 'mul', 5: 'imul1', 6: 'div', 7: 'idiv'}[reg]
            return finish(m, [rm])
        if op == 0xF7:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            if reg in (0, 1):
                imm = read_imm(op_size)
                return finish('test', [rm, Operand('imm', op_size, imm=imm)])
            m = {2: 'not', 3: 'neg', 4: 'mul', 5: 'imul1', 6: 'div', 7: 'idiv'}[reg]
            return finish(m, [rm])
        if op == 0xF8:
            return finish('clc', [])
        if op == 0xF9:
            return finish('stc', [])
        if op == 0xFC:
            return finish('cld', [])
        if op == 0xFD:
            return finish('std', [])
        if op == 0xFE:
            p, reg, rm = self.decode_modrm(p, 1, seg, addr16)
            if reg == 0:
                return finish('inc', [rm])
            elif reg == 1:
                return finish('dec', [rm])
            raise ValueError(f"Unsupported FE /{reg} at 0x{va:08X} in {self.mod.filename}")
        if op == 0xFF:
            p, reg, rm = self.decode_modrm(p, op_size, seg, addr16)
            if reg == 0:
                return finish('inc', [rm])
            elif reg == 1:
                return finish('dec', [rm])
            elif reg == 2:
                return finish('call', [rm])
            elif reg == 4:
                return finish('jmp', [rm])
            elif reg == 6:
                return finish('push', [rm])
            raise ValueError(f"Unsupported FF /{reg} at 0x{va:08X} in {self.mod.filename}")

        raise ValueError(f"Unsupported opcode 0x{op:02X} at 0x{va:08X} in {self.mod.filename}")

    def decode_fpu(self, va, start_p, op, p, seg, addr16, finish):
        modrm = self.u8(p)
        mod = (modrm >> 6) & 3
        reg = (modrm >> 3) & 7
        rm = modrm & 7

        def fin(m, o, new_p):
            length = new_p - start_p
            return Insn(va, length, m, o, op_size=4, addr_size=(2 if addr16 else 4), seg=seg, raw=bytes(self.img[start_p:new_p]))

        if mod != 3:
            # Memory operand FPU instructions
            mem_sz = {
                0xD8: 4, 0xD9: 4, 0xDA: 4, 0xDB: 4,
                0xDC: 8, 0xDD: 8, 0xDE: 2, 0xDF: 2,
            }[op]
            if op == 0xD9 and reg in (5, 7):
                mem_sz = 2
            elif op == 0xDB and reg in (5, 7):
                mem_sz = 10
            elif op == 0xDD and reg == 7:
                mem_sz = 2
            elif op == 0xDF and reg in (4, 6):
                mem_sz = 10
            elif op == 0xDF and reg in (5, 7):
                mem_sz = 8
            p2, _, mem = self.decode_modrm(p, mem_sz, seg, addr16)

            if op == 0xD8:
                m = ['fadd_m32', 'fmul_m32', 'fcom_m32', 'fcomp_m32', 'fsub_m32', 'fsubr_m32', 'fdiv_m32', 'fdivr_m32'][reg]
                return fin(m, [mem], p2)
            elif op == 0xD9:
                m = {0: 'fld_m32', 2: 'fst_m32', 3: 'fstp_m32', 4: 'fldenv', 5: 'fldcw', 6: 'fnstenv', 7: 'fnstcw'}[reg]
                return fin(m, [mem], p2)
            elif op == 0xDA:
                m = ['fiadd_m32', 'fimul_m32', 'ficom_m32', 'ficomp_m32', 'fisub_m32', 'fisubr_m32', 'fidiv_m32', 'fidivr_m32'][reg]
                return fin(m, [mem], p2)
            elif op == 0xDB:
                m = {0: 'fild_m32', 2: 'fist_m32', 3: 'fistp_m32', 5: 'fld_m80', 7: 'fstp_m80'}[reg]
                return fin(m, [mem], p2)
            elif op == 0xDC:
                m = ['fadd_m64', 'fmul_m64', 'fcom_m64', 'fcomp_m64', 'fsub_m64', 'fsubr_m64', 'fdiv_m64', 'fdivr_m64'][reg]
                return fin(m, [mem], p2)
            elif op == 0xDD:
                m = {0: 'fld_m64', 2: 'fst_m64', 3: 'fstp_m64', 4: 'frstor', 6: 'fnsave', 7: 'fnstsw_m16'}[reg]
                return fin(m, [mem], p2)
            elif op == 0xDE:
                m = ['fiadd_m16', 'fimul_m16', 'ficom_m16', 'ficomp_m16', 'fisub_m16', 'fisubr_m16', 'fidiv_m16', 'fidivr_m16'][reg]
                return fin(m, [mem], p2)
            elif op == 0xDF:
                m = {0: 'fild_m16', 2: 'fist_m16', 3: 'fistp_m16', 4: 'fbld', 5: 'fild_m64', 6: 'fbstp', 7: 'fistp_m64'}[reg]
                return fin(m, [mem], p2)
        else:
            p2 = p + 1
            sti = Operand('st', 8, reg=rm)
            if op == 0xD8:
                m = ['fadd_st0_sti', 'fmul_st0_sti', 'fcom_sti', 'fcomp_sti', 'fsub_st0_sti', 'fsubr_st0_sti', 'fdiv_st0_sti', 'fdivr_st0_sti'][reg]
                return fin(m, [sti], p2)
            elif op == 0xD9:
                if reg == 0: return fin('fld_sti', [sti], p2)
                if reg == 1: return fin('fxch', [sti], p2)
                if modrm == 0xD0: return fin('fnop', [], p2)
                tbl = {
                    0xE0: 'fchs', 0xE1: 'fabs', 0xE4: 'ftst', 0xE5: 'fxam',
                    0xE8: 'fld1', 0xE9: 'fldl2t', 0xEA: 'fldl2e', 0xEB: 'fldpi',
                    0xEC: 'fldlg2', 0xED: 'fldln2', 0xEE: 'fldz',
                    0xF0: 'f2xm1', 0xF1: 'fyl2x', 0xF2: 'fptan', 0xF3: 'fpatan',
                    0xF4: 'fxtract', 0xF5: 'fprem1', 0xF6: 'fdecstp', 0xF7: 'fincstp',
                    0xF8: 'fprem', 0xF9: 'fyl2xp1', 0xFA: 'fsqrt', 0xFB: 'fsincos',
                    0xFC: 'frndint', 0xFD: 'fscale', 0xFE: 'fsin', 0xFF: 'fcos',
                }
                if modrm in tbl:
                    return fin(tbl[modrm], [], p2)
            elif op == 0xDA:
                if modrm == 0xE9: return fin('fucompp', [], p2)
            elif op == 0xDB:
                if modrm == 0xE2: return fin('fnclex', [], p2)
                if modrm == 0xE3: return fin('fninit', [], p2)
            elif op == 0xDC:
                m = ['fadd_sti_st0', 'fmul_sti_st0', 'fcom_sti', 'fcomp_sti', 'fsubr_sti_st0', 'fsub_sti_st0', 'fdivr_sti_st0', 'fdiv_sti_st0'][reg]
                return fin(m, [sti], p2)
            elif op == 0xDD:
                m = {0: 'ffree', 2: 'fst_sti', 3: 'fstp_sti', 4: 'fucom_sti', 5: 'fucomp_sti'}[reg]
                return fin(m, [sti], p2)
            elif op == 0xDE:
                if modrm == 0xD9: return fin('fcompp', [], p2)
                m = {0: 'faddp_sti', 1: 'fmulp_sti', 4: 'fsubrp_sti', 5: 'fsubp_sti', 6: 'fdivrp_sti', 7: 'fdivp_sti'}[reg]
                return fin(m, [sti], p2)
            elif op == 0xDF:
                if modrm == 0xE0: return fin('fnstsw_ax', [], p2)

        raise ValueError(f"Unsupported FPU {op:02X} {modrm:02X} at 0x{va:08X} in {self.mod.filename}")


# ---------------------------------------------------------------------------
# Recursive-Descent Disassembler & CFG / Function Discovery
# ---------------------------------------------------------------------------
def analyze_module(mod):
    dec = X86Decoder(mod)

    # First identify definite vs speculative function entries.
    # Definite: entry point, code exports, direct call targets, switch jump-table targets.
    # Speculative: relocated pointers from DATA or immediate constants pointing into CODE
    # (which can be real function pointers/vtables/callbacks OR Borland C++ RTTI / xdsc tables!).
    func_entries = set()
    func_entries.add(mod.entry_va)

    for ename, eva in mod.exports.items():
        if mod.in_code(eva):
            func_entries.add(eva)

    speculative_seeds = set()
    for rva_va, orig_val, new_val in mod.relocs:
        if not mod.in_code(rva_va) and mod.in_code(new_val):
            speculative_seeds.add(new_val)

    insns = {}          # va -> Insn
    switch_tables = {}  # jmp_va -> (table_va, [target_vas])
    code_queue = deque()

    def enqueue(va):
        if mod.in_code(va) and va not in insns:
            code_queue.append(va)

    for fe in sorted(func_entries):
        enqueue(fe)

    def drain_definite():
        while code_queue:
            va = code_queue.popleft()
            if va in insns or not mod.in_code(va):
                continue
            ins = dec.decode(va)
            insns[va] = ins
            next_va = va + ins.length

            # Check for relocated immediates / displacements inside this instruction pointing into CODE
            for off in range(va, next_va):
                if off in mod.reloc_set:
                    target = mod.read_u32(off)
                    if mod.in_code(target):
                        # Is this instruction an indirect jump table `jmp dword ptr [4*reg + table]`?
                        if ins.mnem == 'jmp' and len(ins.ops) == 1 and ins.ops[0].kind == 'mem' and ins.ops[0].scale == 4 and ins.ops[0].disp == target:
                            tbl = []
                            # Scan forward from target (and handle 1-based MSVC tables where target+0 is padding!)
                            tpos = target if target in mod.reloc_set else (target + 4)
                            while tpos in mod.reloc_set and mod.in_code(tpos):
                                tv = mod.read_u32(tpos)
                                if not mod.in_code(tv):
                                    break
                                tbl.append(tv)
                                enqueue(tv)
                                tpos += 4
                            # Scan backward from target - 4 (handles MSVC `neg ecx; jmp [4*ecx + table_end]`),
                            # making sure never to step back into the `jmp` instruction's own disp reloc!
                            bpos = target - 4
                            while bpos in mod.reloc_set and mod.in_code(bpos) and not (va <= bpos < next_va):
                                tv = mod.read_u32(bpos)
                                if not mod.in_code(tv) or tv == target:
                                    break
                                tbl.append(tv)
                                enqueue(tv)
                                bpos -= 4
                            switch_tables[va] = (target, tbl)
                        else:
                            is_imm_target = any(op.kind == 'imm' and (op.imm & 0xFFFFFFFF) == target for op in ins.ops)
                            if is_imm_target:
                                speculative_seeds.add(target)

            m = ins.mnem
            if m == 'call':
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    func_entries.add(op0.imm)
                    enqueue(op0.imm)
                enqueue(next_va)
            elif m == 'jmp':
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    enqueue(op0.imm)
            elif m in ('ret', 'int3'):
                pass
            elif m.startswith('j') or m.startswith('loop'):
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    enqueue(op0.imm)
                enqueue(next_va)
            else:
                enqueue(next_va)

    def looks_like_valid_func(start_va):
        if start_va in insns:
            return True
        if not mod.in_code(start_va):
            return False
        # Must not start inside a switch table
        for _, (tva, tbl) in switch_tables.items():
            if tva <= start_va < tva + len(tbl) * 4:
                return False
        # Must not start with 0x00 0x00 (zero padding / null descriptor)
        if mod.read_u8(start_va) == 0 and mod.read_u8(start_va + 1) == 0:
            return False
        # Speculatively trace reachable blocks; reject on any decode error, out-of-CODE jump,
        # privileged/BCD junk, or consecutive `add [eax], al` (00 00) bytes.
        bad_mnems = {'daa', 'das', 'aaa', 'aas', 'aam', 'aad', 'salc', 'int', 'int3', 'mov_from_seg', 'mov_to_seg', 'push_seg', 'pop_seg'}
        temp = {}
        q = deque([start_va])
        zero_adds = 0
        steps = 0
        while q and steps < 5000:
            v = q.popleft()
            if v in temp or v in insns:
                continue
            if not mod.in_code(v):
                return False
            try:
                ins = dec.decode(v)
            except Exception:
                return False
            if ins.mnem in bad_mnems:
                return False
            if ins.raw == b'\x00\x00':
                zero_adds += 1
                if zero_adds >= 2:
                    return False
            else:
                zero_adds = 0
            # Check jump/call targets are in CODE
            nva = v + ins.length
            if nva > mod.code_hi:
                return False
            temp[v] = ins
            steps += 1
            m = ins.mnem
            if m == 'call':
                op0 = ins.ops[0]
                if op0.kind == 'rel' and not mod.in_code(op0.imm):
                    return False
                q.append(nva)
            elif m == 'jmp':
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    if not mod.in_code(op0.imm):
                        return False
                    q.append(op0.imm)
            elif m == 'ret':
                pass
            elif m.startswith('j') or m.startswith('loop'):
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    if not mod.in_code(op0.imm):
                        return False
                    q.append(op0.imm)
                q.append(nva)
            else:
                q.append(nva)
        return len(temp) > 0

    # Iteratively drain definite code, then validate and promote real speculative seeds
    checked_spec = set()
    while True:
        drain_definite()
        new_specs = sorted(speculative_seeds - checked_spec)
        if not new_specs:
            break
        promoted = False
        for sv in new_specs:
            checked_spec.add(sv)
            if sv in insns:
                func_entries.add(sv)
            elif looks_like_valid_func(sv):
                func_entries.add(sv)
                enqueue(sv)
                promoted = True
        if not promoted:
            break

    # Now build per-function instruction sets via intra-procedural reachability.
    # Also check for IAT jump stubs: `jmp dword ptr [iat_va]` where iat_va is in mod.imports
    iat_stubs = {}  # stub_va -> iat_va
    for va, ins in insns.items():
        if ins.mnem == 'jmp' and len(ins.ops) == 1:
            op0 = ins.ops[0]
            if op0.kind == 'mem' and op0.base is None and op0.index is None and op0.disp in mod.imports:
                iat_stubs[va] = op0.disp
                func_entries.add(va)

    # Identify all jump-table target VAs so we don't mistakenly treat them as separate functions
    jt_targets = set()
    for jmp_va, (tva, targets) in switch_tables.items():
        jt_targets.update(targets)

    # Build functions: for each function entry, trace all reachable instructions
    # stopping at other function entries on `jmp` (tail call).
    sorted_entries = sorted(fe for fe in func_entries if fe in insns)
    entry_set = set(sorted_entries)

    functions = {}  # entry_va -> set of instruction VAs
    for fe in sorted_entries:
        if fe in iat_stubs:
            functions[fe] = {fe}
            continue
        visited = set()
        q = deque([fe])
        while q:
            v = q.popleft()
            if v in visited or v not in insns:
                continue
            visited.add(v)
            ins = insns[v]
            m = ins.mnem
            nva = v + ins.length
            if m == 'call':
                q.append(nva)
            elif m == 'jmp':
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    if op0.imm not in entry_set:
                        q.append(op0.imm)
                elif v in switch_tables:
                    for tv in switch_tables[v][1]:
                        q.append(tv)
            elif m in ('ret', 'int3'):
                pass
            elif m.startswith('j') or m.startswith('loop'):
                op0 = ins.ops[0]
                if op0.kind == 'rel':
                    if op0.imm not in entry_set:
                        q.append(op0.imm)
                q.append(nva)
            else:
                # Fallthrough: even if nva happens to be in entry_set (e.g. a secondary entry or label),
                # if it falls through directly from previous instruction, check if nva is a real function or tail fallthrough.
                if nva not in entry_set:
                    q.append(nva)
        functions[fe] = visited

    return insns, functions, switch_tables, iat_stubs


# ---------------------------------------------------------------------------
# C Code Emitter
# ---------------------------------------------------------------------------
def c_reg_read(reg, size):
    if size == 4:
        return f'ctx->{REG32[reg]}'
    elif size == 2:
        return f'R16(ctx->{REG32[reg]})'
    else:
        if reg < 4:
            return f'RL8(ctx->{REG32[reg]})'
        else:
            return f'RH8(ctx->{REG32[reg - 4]})'

def c_reg_write(reg, size, expr):
    if size == 4:
        return f'ctx->{REG32[reg]} = ({expr});'
    elif size == 2:
        return f'W16(ctx->{REG32[reg]}, ({expr}));'
    else:
        if reg < 4:
            return f'WL8(ctx->{REG32[reg]}, ({expr}));'
        else:
            return f'WH8(ctx->{REG32[reg - 4]}, ({expr}));'

def c_ea(op):
    parts = []
    if op.seg == 'fs':
        parts.append('TIB_BASE')
    if op.addr16:
        if op.base is not None:
            parts.append(f'(ctx->{REG32[op.base]} & 0xFFFFu)')
        if op.index is not None:
            parts.append(f'(ctx->{REG32[op.index]} & 0xFFFFu)')
        if op.disp != 0 or not parts:
            parts.append(f'0x{(op.disp & 0xFFFF):X}u')
        if op.seg == 'fs':
            inner = ' + '.join(parts[1:]) if len(parts) > 1 else '0u'
            return f'(uint32_t)(TIB_BASE + (({inner}) & 0xFFFFu))'
        return f'(uint32_t)(({" + ".join(parts)}) & 0xFFFFu)'
    else:
        if op.base is not None:
            parts.append(f'ctx->{REG32[op.base]}')
        if op.index is not None:
            if op.scale == 1:
                parts.append(f'ctx->{REG32[op.index]}')
            else:
                parts.append(f'(ctx->{REG32[op.index]} * {op.scale}u)')
        if op.disp != 0 or not parts:
            parts.append(f'0x{(op.disp & 0xFFFFFFFF):X}u')
        return f'(uint32_t)({" + ".join(parts)})'

def c_op_read(op, ea_var=None):
    if op.kind == 'reg':
        return c_reg_read(op.reg, op.size)
    elif op.kind == 'imm':
        mask = (1 << (op.size * 8)) - 1
        return f'0x{(op.imm & mask):X}u'
    elif op.kind == 'mem':
        ea = ea_var if ea_var else c_ea(op)
        fn = {1: 'MEM8', 2: 'MEM16', 4: 'MEM32'}[op.size]
        return f'{fn}({ea})'
    raise ValueError(f'bad read op {op.kind}')

def c_op_write(op, expr, ea_var=None):
    if op.kind == 'reg':
        return c_reg_write(op.reg, op.size, expr)
    elif op.kind == 'mem':
        ea = ea_var if ea_var else c_ea(op)
        fn = {1: 'W_MEM8', 2: 'W_MEM16', 4: 'W_MEM32'}[op.size]
        return f'{fn}({ea}, ({expr}));'
    raise ValueError(f'bad write op {op.kind}')

CC_EXPR = {
    'o':  '(ctx->of)',
    'no': '(!ctx->of)',
    'b':  '(ctx->cf)',
    'ae': '(!ctx->cf)',
    'e':  '(ctx->zf)',
    'ne': '(!ctx->zf)',
    'be': '(ctx->cf || ctx->zf)',
    'a':  '(!ctx->cf && !ctx->zf)',
    's':  '(ctx->sf)',
    'ns': '(!ctx->sf)',
    'p':  '(ctx->pf)',
    'np': '(!ctx->pf)',
    'l':  '(ctx->sf != ctx->of)',
    'ge': '(ctx->sf == ctx->of)',
    'le': '(ctx->zf || (ctx->sf != ctx->of))',
    'g':  '(!ctx->zf && (ctx->sf == ctx->of))',
}

def emit_insn(ins, func_vas, entry_set, switch_tables, iat_stubs, resolved_iat, all_func_vas, setjmp_vas, longjmp_vas):
    m = ins.mnem
    ops = ins.ops
    va = ins.addr
    nva = va + ins.length
    out = []

    def emit_target_jmp(target):
        if target in func_vas:
            return f'goto L_{target:08X};'
        elif target in entry_set:
            return f'fn_{target:08X}(ctx); return;'
        else:
            return f'recomp_call(ctx, 0x{target:08X}u); return;'

    # Basic data movement
    if m == 'nop' or m == 'wait' or m == 'fnop':
        return ''
    if m == 'mov':
        return c_op_write(ops[0], c_op_read(ops[1]))
    if m == 'movzx':
        return c_op_write(ops[0], f'(uint32_t)({c_op_read(ops[1])})')
    if m == 'movsx':
        stype = {1: 'int8_t', 2: 'int16_t'}[ops[1].size]
        return c_op_write(ops[0], f'(uint32_t)(int32_t)({stype})({c_op_read(ops[1])})')
    if m == 'lea':
        return c_op_write(ops[0], c_ea(ops[1]))
    if m == 'xchg':
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_ea(ops[0])}; uint32_t _t = {c_op_read(ops[0], "_ea")}; {c_op_write(ops[0], c_op_read(ops[1]), "_ea")} {c_op_write(ops[1], "_t")} }}'
        elif ops[1].kind == 'mem':
            return f'{{ uint32_t _ea = {c_ea(ops[1])}; uint32_t _t = {c_op_read(ops[1], "_ea")}; {c_op_write(ops[1], c_op_read(ops[0]), "_ea")} {c_op_write(ops[0], "_t")} }}'
        else:
            return f'{{ uint32_t _t = {c_op_read(ops[0])}; {c_op_write(ops[0], c_op_read(ops[1]))} {c_op_write(ops[1], "_t")} }}'

    # Stack
    if m == 'push':
        sz = ops[0].size
        if sz == 2:
            return f'PUSH16(ctx, {c_op_read(ops[0])});'
        else:
            return f'PUSH32(ctx, {c_op_read(ops[0])});'
    if m == 'pop':
        sz = ops[0].size
        if sz == 2:
            if ops[0].kind == 'mem':
                return f'{{ uint16_t _v = POP16(ctx); {c_op_write(ops[0], "_v")} }}'
            return c_op_write(ops[0], 'POP16(ctx)')
        else:
            if ops[0].kind == 'mem':
                return f'{{ uint32_t _v = POP32(ctx); {c_op_write(ops[0], "_v")} }}'
            return c_op_write(ops[0], 'POP32(ctx)')
    if m == 'pushad':
        return '{ uint32_t _sp = ctx->esp; PUSH32(ctx, ctx->eax); PUSH32(ctx, ctx->ecx); PUSH32(ctx, ctx->edx); PUSH32(ctx, ctx->ebx); PUSH32(ctx, _sp); PUSH32(ctx, ctx->ebp); PUSH32(ctx, ctx->esi); PUSH32(ctx, ctx->edi); }'
    if m == 'popad':
        return '{ ctx->edi = POP32(ctx); ctx->esi = POP32(ctx); ctx->ebp = POP32(ctx); ctx->esp += 4; ctx->ebx = POP32(ctx); ctx->edx = POP32(ctx); ctx->ecx = POP32(ctx); ctx->eax = POP32(ctx); }'
    if m == 'pushfd':
        return 'PUSH32(ctx, get_eflags(ctx));'
    if m == 'popfd':
        return 'set_eflags(ctx, POP32(ctx));'
    if m == 'push_seg' or m == 'push_fs' or m == 'push_gs':
        return 'PUSH32(ctx, 0);'
    if m == 'pop_seg' or m == 'pop_fs' or m == 'pop_gs':
        return 'ctx->esp += 4;'
    if m == 'mov_from_seg':
        return c_op_write(ops[0], '0')
    if m == 'mov_to_seg':
        return ''
    if m == 'leave':
        return '{ ctx->esp = ctx->ebp; ctx->ebp = POP32(ctx); }'
    if m == 'enter':
        return f'{{ PUSH32(ctx, ctx->ebp); ctx->ebp = ctx->esp; ctx->esp -= 0x{ops[0].imm:X}u; }}'

    # Conversions
    if m == 'cbw':
        return 'W16(ctx->eax, (uint16_t)(int16_t)(int8_t)RL8(ctx->eax));'
    if m == 'cwde':
        return 'ctx->eax = (uint32_t)(int32_t)(int16_t)R16(ctx->eax);'
    if m == 'cwd':
        return 'W16(ctx->edx, (R16(ctx->eax) & 0x8000u) ? 0xFFFFu : 0u);'
    if m == 'cdq':
        return 'ctx->edx = (ctx->eax & 0x80000000u) ? 0xFFFFFFFFu : 0u;'

    # Flags
    if m == 'clc': return 'ctx->cf = 0;'
    if m == 'stc': return 'ctx->cf = 1;'
    if m == 'cmc': return 'ctx->cf ^= 1;'
    if m == 'cld': return 'ctx->df = 0;'
    if m == 'std': return 'ctx->df = 1;'
    if m == 'lahf': return 'WH8(ctx->eax, get_lahf(ctx));'
    if m == 'sahf': return 'set_sahf(ctx, RH8(ctx->eax));'
    if m == 'salc': return 'WL8(ctx->eax, ctx->cf ? 0xFFu : 0u);'

    # ALU binary ops
    if m in ('add', 'adc', 'sub', 'sbb', 'and', 'or', 'xor'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_ea(ops[0])}; uint32_t _r = op_{m}{bits}(ctx, {c_op_read(ops[0], "_ea")}, {c_op_read(ops[1])}); {c_op_write(ops[0], "_r", "_ea")} }}'
        return c_op_write(ops[0], f'op_{m}{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])})')

    if m == 'cmp':
        bits = ops[0].size * 8
        return f'op_sub{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])});'
    if m == 'test':
        bits = ops[0].size * 8
        return f'op_and{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])});'

    # Unary ALU
    if m in ('inc', 'dec', 'neg'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_ea(ops[0])}; uint32_t _r = op_{m}{bits}(ctx, {c_op_read(ops[0], "_ea")}); {c_op_write(ops[0], "_r", "_ea")} }}'
        return c_op_write(ops[0], f'op_{m}{bits}(ctx, {c_op_read(ops[0])})')
    if m == 'not':
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_ea(ops[0])}; {c_op_write(ops[0], "~" + c_op_read(ops[0], "_ea"), "_ea")} }}'
        return c_op_write(ops[0], f'~({c_op_read(ops[0])})')

    # Shifts / Rotates
    if m in ('shl', 'shr', 'sar', 'rol', 'ror', 'rcl', 'rcr'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_ea(ops[0])}; uint32_t _r = op_{m}{bits}(ctx, {c_op_read(ops[0], "_ea")}, {c_op_read(ops[1])}); {c_op_write(ops[0], "_r", "_ea")} }}'
        return c_op_write(ops[0], f'op_{m}{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])})')

    if m in ('shld', 'shrd'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_ea(ops[0])}; uint32_t _r = op_{m}{bits}(ctx, {c_op_read(ops[0], "_ea")}, {c_op_read(ops[1])}, {c_op_read(ops[2])}); {c_op_write(ops[0], "_r", "_ea")} }}'
        return c_op_write(ops[0], f'op_{m}{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])}, {c_op_read(ops[2])})')

    # Bit ops
    if m in ('bt', 'bts', 'btr', 'btc'):
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'op_{m}_mem{bits}(ctx, {c_ea(ops[0])}, {c_op_read(ops[1])});'
        return c_op_write(ops[0], f'op_{m}_reg{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])})')
    if m in ('bsf', 'bsr'):
        bits = ops[0].size * 8
        return f'{{ uint32_t _r = op_{m}{bits}(ctx, {c_op_read(ops[1])}); if (!ctx->zf) {{ {c_op_write(ops[0], "_r")} }} }}'
    if m == 'xadd':
        bits = ops[0].size * 8
        if ops[0].kind == 'mem':
            return f'{{ uint32_t _ea = {c_ea(ops[0])}; uint32_t _a = {c_op_read(ops[0], "_ea")}; uint32_t _b = {c_op_read(ops[1])}; {c_op_write(ops[0], f"op_add{bits}(ctx, _a, _b)", "_ea")} {c_op_write(ops[1], "_a")} }}'
        return f'{{ uint32_t _a = {c_op_read(ops[0])}; uint32_t _b = {c_op_read(ops[1])}; {c_op_write(ops[0], f"op_add{bits}(ctx, _a, _b)")} {c_op_write(ops[1], "_a")} }}'

    # Mul / Div
    if m in ('mul', 'imul1', 'div', 'idiv'):
        bits = ops[0].size * 8
        return f'op_{m}{bits}(ctx, {c_op_read(ops[0])});'
    if m == 'imul':
        bits = ops[0].size * 8
        if len(ops) == 2:
            return c_op_write(ops[0], f'op_imul2_{bits}(ctx, {c_op_read(ops[0])}, {c_op_read(ops[1])})')
        else:
            return c_op_write(ops[0], f'op_imul2_{bits}(ctx, {c_op_read(ops[1])}, {c_op_read(ops[2])})')

    # BCD / misc
    if m in ('daa', 'das', 'aaa', 'aas', 'xlatb'):
        return f'op_{m}(ctx);'
    if m in ('aam', 'aad'):
        return f'op_{m}(ctx, 0x{ops[0].imm:X}u);'
    if m == 'rdtsc':
        return 'ctx->eax = 0; ctx->edx = 0;'

    # String instructions
    if m in ('movsb', 'movsw', 'movsd', 'stosb', 'stosw', 'stosd', 'lodsb', 'lodsw', 'lodsd', 'cmpsb', 'cmpsw', 'cmpsd', 'scasb', 'scasw', 'scasd'):
        if ins.rep:
            return f'op_{ins.rep}_{m}(ctx);'
        return f'op_{m}(ctx);'

    # Setcc
    if m.startswith('set') and m[3:] in CC_EXPR:
        return c_op_write(ops[0], f'({CC_EXPR[m[3:]]} ? 1u : 0u)')

    # Control flow
    if m == 'jmp':
        op0 = ops[0]
        if op0.kind == 'rel':
            return emit_target_jmp(op0.imm)
        elif va in iat_stubs:
            iat_va = iat_stubs[va]
            target = resolved_iat[iat_va]
            if target >= THUNK_BASE:
                return f'win32_thunk(ctx, 0x{target:08X}u); return;'
            elif target in all_func_vas:
                return f'fn_{target:08X}(ctx); return;'
            else:
                return f'recomp_call(ctx, 0x{target:08X}u); return;'
        elif va in switch_tables:
            tva, targets = switch_tables[va]
            cases = []
            for tv in sorted(set(targets)):
                cases.append(f'case 0x{tv:08X}u: {emit_target_jmp(tv)}')
            return f'{{ uint32_t _jt = {c_op_read(op0)}; switch (_jt) {{ {" ".join(cases)} default: recomp_call(ctx, _jt); return; }} }}'
        else:
            return f'{{ uint32_t _jt = {c_op_read(op0)}; recomp_call(ctx, _jt); return; }}'

    if m == 'call':
        op0 = ops[0]
        if op0.kind == 'rel':
            t = op0.imm
            if t in setjmp_vas:
                return f'{{ uint32_t _jb = MEM32(ctx->esp); jmp_buf* _hjb = host_setjmp_prepare(ctx, _jb, 0x{nva:08X}u); int _lj = setjmp(*_hjb); if (_lj == 0) {{ ctx->eax = 0; }} else {{ host_longjmp_restore(ctx, _jb, _lj); }} }}'
            if t in longjmp_vas:
                return f'PUSH32(ctx, 0x{nva:08X}u); host_longjmp_exec(ctx);'
            if t in iat_stubs:
                target = resolved_iat[iat_stubs[t]]
                if target >= THUNK_BASE:
                    return f'PUSH32(ctx, 0x{nva:08X}u); win32_thunk(ctx, 0x{target:08X}u);'
                elif target in all_func_vas:
                    return f'PUSH32(ctx, 0x{nva:08X}u); fn_{target:08X}(ctx);'
                else:
                    return f'PUSH32(ctx, 0x{nva:08X}u); recomp_call(ctx, 0x{target:08X}u);'
            return f'PUSH32(ctx, 0x{nva:08X}u); fn_{t:08X}(ctx);'
        elif op0.kind == 'mem' and op0.base is None and op0.index is None and op0.disp in resolved_iat:
            target = resolved_iat[op0.disp]
            if target >= THUNK_BASE:
                return f'PUSH32(ctx, 0x{nva:08X}u); win32_thunk(ctx, 0x{target:08X}u);'
            elif target in all_func_vas:
                return f'PUSH32(ctx, 0x{nva:08X}u); fn_{target:08X}(ctx);'
            else:
                return f'PUSH32(ctx, 0x{nva:08X}u); recomp_call(ctx, 0x{target:08X}u);'
        else:
            return f'{{ uint32_t _ct = {c_op_read(op0)}; PUSH32(ctx, 0x{nva:08X}u); recomp_call(ctx, _ct); }}'

    if m == 'ret':
        imm = ops[0].imm if ops else 0
        if imm == 0:
            return 'ctx->eip = POP32(ctx); return;'
        else:
            return f'ctx->eip = POP32(ctx); ctx->esp += 0x{imm:X}u; return;'

    if m == 'jecxz':
        return f'if (ctx->ecx == 0) {{ {emit_target_jmp(ops[0].imm)} }}'
    if m == 'loop':
        return f'if (--ctx->ecx != 0) {{ {emit_target_jmp(ops[0].imm)} }}'
    if m == 'loope':
        return f'if (--ctx->ecx != 0 && ctx->zf) {{ {emit_target_jmp(ops[0].imm)} }}'
    if m == 'loopne':
        return f'if (--ctx->ecx != 0 && !ctx->zf) {{ {emit_target_jmp(ops[0].imm)} }}'

    if m.startswith('j') and m[1:] in CC_EXPR:
        return f'if ({CC_EXPR[m[1:]]}) {{ {emit_target_jmp(ops[0].imm)} }}'

    if m in ('int3', 'int'):
        return f'recomp_trap(ctx, 0x{va:08X}u); return;'

    # x87 FPU
    if m.startswith('f'):
        if len(ops) == 0:
            return f'fpu_{m}(ctx);'
        elif ops[0].kind == 'mem':
            return f'fpu_{m}(ctx, {c_ea(ops[0])});'
        elif ops[0].kind == 'st':
            return f'fpu_{m}(ctx, {ops[0].reg});'

    raise ValueError(f'Unhandled mnemonic {m} at 0x{va:08X}')


# ---------------------------------------------------------------------------
# Main Recompiler Pipeline
# ---------------------------------------------------------------------------
def main():
    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), '..'))
    ap = argparse.ArgumentParser(description='Static x86-32 PE -> C Recompiler for Smart Games Puzzle Challenge 2 & 3')
    ap.add_argument('--game', '-g', default='auto', choices=['auto', 'sg2', 'sg3'],
                    help='Target game (sg2, sg3, or auto-detect from --input)')
    ap.add_argument('--input', '-i', default=None,
                    help='Path to the game dump root folder or CMN folder containing the game EXE, DLLs, and *.PDL files')
    ap.add_argument('--out', '-o', default=None,
                    help='Output directory for generated C files (default: src/generated/<game>)')
    args = ap.parse_args()

    game = args.game
    search_root = args.input

    if game == 'auto':
        if search_root and os.path.isdir(search_root):
            if find_file_ci(search_root, 'sgpc3.exe'):
                game = 'sg3'
            elif find_file_ci(search_root, 'sgpc2.exe'):
                game = 'sg2'
            else:
                sys.exit(f'ERROR: Could not find Sgpc2.exe or sgpc3.exe in {search_root!r}')
        else:
            game = 'sg2'

    exe_name = 'sgpc3.exe' if game == 'sg3' else 'Sgpc2.exe'
    if not search_root:
        default_cands = (
            [os.path.join(repo_root, 'SmartGames - Puzzle Challenge 3'), os.path.join(repo_root, 'dumps', 'sg3')]
            if game == 'sg3' else
            [os.path.join(repo_root, 'SmartGames - Puzzle Challenge 2'), os.path.join(repo_root, 'dumps', 'sg2')]
        )
        for cand in default_cands:
            if os.path.isdir(cand) and find_file_ci(cand, exe_name):
                search_root = cand
                break
        if not search_root:
            sys.exit(f'ERROR: Could not find {exe_name}. Pass --input <path-to-{game}-dump>.')

    if not os.path.isdir(search_root):
        sys.exit(f'ERROR: Input directory does not exist: {search_root!r}')

    exe_path = find_file_ci(search_root, exe_name)
    if not exe_path:
        sys.exit(f'ERROR: Could not find {exe_name} anywhere under {search_root!r}')

    cmn_dir = os.path.dirname(exe_path)
    dmawin_path = find_file_ci(cmn_dir, 'DMAWIN.DLL') or find_file_ci(search_root, 'DMAWIN.DLL')
    sgdll_path  = find_file_ci(cmn_dir, 'SG.DLL') or find_file_ci(search_root, 'SG.DLL')
    pdl_files   = find_all_ext_ci(cmn_dir, '.pdl') or find_all_ext_ci(search_root, '.pdl')

    missing = []
    if not dmawin_path: missing.append('DMAWIN.DLL')
    if not sgdll_path:  missing.append('SG.DLL')
    if len(pdl_files) == 0: missing.append('*.PDL puzzle modules')
    if missing:
        sys.exit(f'ERROR: Missing required {game.upper()} binaries under {search_root!r}: {", ".join(missing)}')

    with open(exe_path, 'rb') as ef:
        sha = hashlib.sha256(ef.read()).hexdigest()
    if sha == VERIFIED_SHA256[game]:
        print(f'[{game}] Verified {os.path.basename(exe_path)} (SHA-256 matches known US retail build)')
    else:
        print(f'[{game}] WARNING: {os.path.basename(exe_path)} SHA-256 ({sha}) differs from verified build ({VERIFIED_SHA256[game]}); continuing...')

    gen_dir = args.out or os.path.join(repo_root, 'src', 'generated', game)
    os.makedirs(gen_dir, exist_ok=True)

    # Order: main exe, DMAWIN.DLL, SG.DLL, then all *.PDL alphabetically
    mod_files = [exe_path, dmawin_path, sgdll_path]
    seen = {os.path.basename(f).lower() for f in mod_files}
    for f in pdl_files:
        if os.path.basename(f).lower() not in seen:
            seen.add(os.path.basename(f).lower())
            mod_files.append(f)

    # Assign non-overlapping fixed guest base addresses
    modules = []
    next_dll_base = 0x01000000
    for idx, f in enumerate(mod_files):
        if idx == 0:
            base = 0x00400000  # Sgpc2.exe at preferred base
        else:
            base = next_dll_base
        m = PEModule(f, base)
        modules.append(m)
        if idx > 0:
            step = (m.size_of_image + 0xFFFFF) & ~0xFFFFF
            next_dll_base += max(step, 0x00100000)

    assert next_dll_base <= HEAP_BASE, f'DLLs overflowed HEAP_BASE: 0x{next_dll_base:X}'

    mod_by_name = {m.name_lower: m for m in modules}

    # Resolve all imports across all modules -> either internal guest export VA or synthetic Win32 thunk VA
    win32_thunks = {}        # (dll_lower, func_name) -> thunk_va
    win32_thunk_list = []    # list of (thunk_va, dll_lower, func_name)
    resolved_iat = {}        # iat_va -> target_va

    def get_win32_thunk(dll, fn):
        key = (dll, fn)
        if key not in win32_thunks:
            tva = THUNK_BASE + len(win32_thunk_list) * 4
            win32_thunks[key] = tva
            win32_thunk_list.append((tva, dll, fn))
        return win32_thunks[key]

    for m in modules:
        for iat_va, (dll, fn) in m.imports.items():
            if dll in mod_by_name:
                target_mod = mod_by_name[dll]
                if fn in target_mod.exports:
                    tva = target_mod.exports[fn]
                else:
                    raise ValueError(f'Missing export {fn} in {dll} (imported by {m.filename})')
            else:
                tva = get_win32_thunk(dll, fn)
            m.write_u32(iat_va, tva)
            resolved_iat[iat_va] = tva

    # Analyze all 23 modules
    analyzed = {}
    all_func_vas = set()
    total_insns = 0
    total_funcs = 0
    for m in modules:
        insns, functions, switch_tables, iat_stubs = analyze_module(m)
        analyzed[m.name_lower] = (insns, functions, switch_tables, iat_stubs)
        all_func_vas.update(functions.keys())
        total_insns += len(insns)
        total_funcs += len(functions)
        print(f'Analyzed {m.filename:15s} @ 0x{m.target_base:08X}..0x{m.target_base+m.size_of_image:08X}: {len(functions):4d} funcs, {len(insns):5d} insns, {len(switch_tables):2d} switches')

    print(f'TOTAL: {len(modules)} modules, {total_funcs} functions, {total_insns} instructions, {len(win32_thunk_list)} Win32 thunks')

    # Emit header declaring all functions
    with open(os.path.join(gen_dir, 'recomp_funcs.h'), 'w') as hf:
        hf.write('#pragma once\n#include "../../runtime/cpu.h"\n\n')
        for va in sorted(all_func_vas):
            hf.write(f'void fn_{va:08X}(CpuCtx* ctx);\n')

    # Detect Borland & MSVC setjmp / longjmp VAs across all modules
    borland_sj_sig = bytes.fromhex('89 28 89 58 04 89 78 08 89 70 0c 89 60 10 89 48 14')
    msvc_sj_sig    = bytes.fromhex('8b 54 24 04 89 2a 89 5a 04 89 7a 08 89 72 0c 89 62 10')
    msvc_lj_sig    = bytes.fromhex('8b 5c 24 04 8b 2b 8b 73 18')
    setjmp_vas = set()
    longjmp_vas = set()
    for m in modules:
        pos = m.image.find(borland_sj_sig)
        if pos != -1:
            sj_va = m.target_base + pos - 0x12
            lj_va = m.target_base + pos + 0x24
            setjmp_vas.add(sj_va)
            longjmp_vas.add(lj_va)
            print(f'Detected Borland setjmp=0x{sj_va:08X} longjmp=0x{lj_va:08X} in {m.filename}')
        pos2 = m.image.find(msvc_sj_sig)
        if pos2 != -1:
            sj_va = m.target_base + pos2
            setjmp_vas.add(sj_va)
            print(f'Detected MSVC _setjmp3=0x{sj_va:08X} in {m.filename}')
        pos3 = m.image.find(msvc_lj_sig)
        if pos3 != -1:
            lj_va = m.target_base + pos3
            longjmp_vas.add(lj_va)
            print(f'Detected MSVC longjmp=0x{lj_va:08X} in {m.filename}')

    # Emit C file per module
    for m in modules:
        insns, functions, switch_tables, iat_stubs = analyzed[m.name_lower]
        entry_set = set(functions.keys())
        out_path = os.path.join(gen_dir, f'recomp_{m.cname}.c')
        draw_char_bf_vas = set()
        if m.name_lower == 'dmawin.dll':
            for exp_name, exp_va in m.exports.items():
                if exp_name.lower() in ('draw_char_bf', '_draw_char_bf'):
                    draw_char_bf_vas.add(exp_va)
        with open(out_path, 'w') as cf:
            cf.write(f'/* Auto-generated static recompilation of {m.filename} @ 0x{m.target_base:08X} */\n')
            cf.write('#include "recomp_funcs.h"\n')
            if draw_char_bf_vas:
                cf.write('extern int  display_hires_glyph_begin(int x, int y, int w, int h, uint8_t ch, uint8_t color_idx);\n')
                cf.write('extern void display_hires_glyph_end(int token);\n')
            cf.write('\n')
            for fe in sorted(functions.keys()):
                if fe in longjmp_vas:
                    cf.write(f'void fn_{fe:08X}(CpuCtx* ctx) {{\n    host_longjmp_exec(ctx);\n}}\n\n')
                    continue
                is_draw_char = (fe in draw_char_bf_vas)
                fvas = sorted(functions[fe])
                fvas_set = functions[fe]
                # Determine which VAs inside this function need labels
                needed_labels = set()
                for idx_v, va in enumerate(fvas):
                    ins = insns[va]
                    if ins.mnem == 'jmp' and len(ins.ops) == 1:
                        if ins.ops[0].kind == 'rel' and ins.ops[0].imm in fvas_set:
                            needed_labels.add(ins.ops[0].imm)
                        elif va in switch_tables:
                            for tv in switch_tables[va][1]:
                                if tv in fvas_set:
                                    needed_labels.add(tv)
                    elif (ins.mnem.startswith('j') or ins.mnem.startswith('loop')) and ins.ops and ins.ops[0].kind == 'rel':
                        if ins.ops[0].imm in fvas_set:
                            needed_labels.add(ins.ops[0].imm)
                    if ins.mnem not in ('jmp', 'ret', 'int3'):
                        nva = va + ins.length
                        next_in_order = fvas[idx_v + 1] if (idx_v + 1) < len(fvas) else None
                        if nva != next_in_order and nva in fvas_set:
                            needed_labels.add(nva)

                if is_draw_char:
                    cf.write(f'static void fn_{fe:08X}_impl(CpuCtx* ctx) {{\n')
                else:
                    cf.write(f'void fn_{fe:08X}(CpuCtx* ctx) {{\n')
                for idx_v, va in enumerate(fvas):
                    ins = insns[va]
                    if va in needed_labels:
                        cf.write(f'L_{va:08X}:\n')
                    stmt = emit_insn(ins, fvas_set, entry_set, switch_tables, iat_stubs, resolved_iat, all_func_vas, setjmp_vas, longjmp_vas)
                    if stmt:
                        cf.write(f'    {stmt}\n')
                    # Check if fallthrough goes to a non-adjacent address or another function entry
                    mn = ins.mnem
                    is_term = (mn in ('jmp', 'ret', 'int3'))
                    if not is_term:
                        nva = va + ins.length
                        next_in_order = fvas[idx_v + 1] if (idx_v + 1) < len(fvas) else None
                        if nva != next_in_order:
                            if nva in fvas_set:
                                cf.write(f'    goto L_{nva:08X};\n')
                            elif nva in entry_set:
                                cf.write(f'    fn_{nva:08X}(ctx); return;\n')
                            else:
                                cf.write(f'    recomp_call(ctx, 0x{nva:08X}u); return;\n')
                cf.write('}\n\n')
                if is_draw_char:
                    cf.write(f'void fn_{fe:08X}(CpuCtx* ctx) {{\n')
                    cf.write('    int32_t  _gx = (int32_t)MEM32(ctx->esp + 4u);\n')
                    cf.write('    int32_t  _gy = (int32_t)MEM32(ctx->esp + 8u);\n')
                    cf.write('    uint8_t  _ch = (uint8_t)MEM32(ctx->esp + 12u);\n')
                    cf.write('    uint32_t _fv = MEM32(ctx->esp + 16u);\n')
                    cf.write('    uint8_t  _co = (uint8_t)MEM32(ctx->esp + 20u);\n')
                    cf.write('    int _tok = -1;\n')
                    cf.write('    if (_fv && _fv + 0x406u < GUEST_MEM_SIZE) {\n')
                    cf.write('        int _gw = (int)MEM16(_fv + 6u + (uint32_t)_ch * 2u);\n')
                    cf.write('        int _gh = (int)MEM16(_fv + 4u);\n')
                    cf.write('        _tok = display_hires_glyph_begin(_gx, _gy, _gw, _gh, _ch, _co);\n')
                    cf.write('    }\n')
                    cf.write(f'    fn_{fe:08X}_impl(ctx);\n')
                    cf.write('    display_hires_glyph_end(_tok);\n')
                    cf.write('}\n\n')

    # Emit dispatch table + Win32 thunk table + module/export registry + compressed/raw images
    # Store module initial images in a compact binary blob (recomp_images.c) using RLE for zero runs
    with open(os.path.join(gen_dir, 'recomp_tables.c'), 'w') as tf:
        tf.write('#include "recomp_funcs.h"\n#include <string.h>\n\n')

        # 1. Function dispatch table
        sorted_funcs = sorted(all_func_vas)
        tf.write(f'const RecompFuncEntry g_recomp_funcs[{len(sorted_funcs)}] = {{\n')
        for va in sorted_funcs:
            tf.write(f'    {{ 0x{va:08X}u, fn_{va:08X} }},\n')
        tf.write('};\n')
        tf.write(f'const uint32_t g_recomp_func_count = {len(sorted_funcs)}u;\n\n')

        # 2. Win32 thunk table
        tf.write(f'const Win32ThunkEntry g_win32_thunks[{len(win32_thunk_list)}] = {{\n')
        for tva, dll, fn in win32_thunk_list:
            tf.write(f'    {{ 0x{tva:08X}u, "{dll}", "{fn}" }},\n')
        tf.write('};\n')
        tf.write(f'const uint32_t g_win32_thunk_count = {len(win32_thunk_list)}u;\n\n')

        # 3. Module & Export metadata (for LoadLibraryA / GetProcAddress / GetModuleHandleA / DllEntryPoint)
        all_exports = []
        for m in modules:
            for ord_num, (ename, eva) in sorted(m.exports_by_ord.items()):
                all_exports.append((m.name_lower, ename, ord_num, eva))
        tf.write(f'const GuestExportEntry g_guest_exports[{len(all_exports)}] = {{\n')
        for mname, ename, ord_num, eva in all_exports:
            tf.write(f'    {{ "{mname}", "{ename}", {ord_num}u, 0x{eva:08X}u }},\n')
        tf.write('};\n')
        tf.write(f'const uint32_t g_guest_export_count = {len(all_exports)}u;\n\n')

        tf.write(f'const GuestModuleInfo g_guest_modules[{len(modules)}] = {{\n')
        for m in modules:
            rsrc_rva, rsrc_sz = m.dirs[2]
            tf.write(f'    {{ "{m.name_lower}", 0x{m.target_base:08X}u, 0x{m.size_of_image:08X}u, 0x{m.entry_va:08X}u, 0x{rsrc_rva:08X}u, 0x{rsrc_sz:08X}u }},\n')
        tf.write('};\n')
        tf.write(f'const uint32_t g_guest_module_count = {len(modules)}u;\n\n')

        # 4. Emit relocated non-zero chunks of every module image (skipping CODE since code is recompiled,
        # WAIT: keep CODE too! Because jump tables or constants or checksums or read-only data might read CODE!)
        # Actually, non-zero bytes across ALL 23 images (including CODE + DATA + .rsrc) is only ~1.1 MB!
        # Let's emit as simple (va, len, offset) chunks referencing a single byte array.
        blob = bytearray()
        chunks = []
        for m in modules:
            img = m.image
            n = len(img)
            i = 0
            while i < n:
                # Skip runs of >= 32 zero bytes
                if img[i] == 0:
                    j = i
                    while j < n and img[j] == 0:
                        j += 1
                    if j - i >= 32:
                        i = j
                        continue
                # Collect non-zero chunk until a run of >= 32 zero bytes
                start = i
                while i < n:
                    if img[i] == 0:
                        j = i
                        while j < n and img[j] == 0:
                            j += 1
                        if j - i >= 32:
                            break
                        i = j
                    else:
                        i += 1
                chunk_data = img[start:i]
                chunks.append((m.target_base + start, len(chunk_data), len(blob)))
                blob.extend(chunk_data)

        print(f'Embedded image blob size: {len(blob)} bytes across {len(chunks)} chunks')
        tf.write(f'const uint8_t g_guest_image_blob[{len(blob)}] = {{\n')
        for off in range(0, len(blob), 24):
            row = ','.join(str(b) for b in blob[off:off+24])
            tf.write(f'    {row},\n')
        tf.write('};\n\n')

        tf.write(f'const GuestImageChunk g_guest_image_chunks[{len(chunks)}] = {{\n')
        for va, ln, off in chunks:
            tf.write(f'    {{ 0x{va:08X}u, 0x{ln:08X}u, 0x{off:08X}u }},\n')
        tf.write('};\n')
        tf.write(f'const uint32_t g_guest_image_chunk_count = {len(chunks)}u;\n')

    print('Recompilation code generation complete!')


if __name__ == '__main__':
    main()
