#!/usr/bin/env python3
"""Compile XeGfxSafe.c with Apple clang (COFF x86_64) and link into a PE32+ UEFI Application."""

from pathlib import Path
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
SRC = HERE / 'XeGfxSafe.c'
OBJ = HERE / 'XeGfxSafe.obj'
EFI = HERE / 'XeGfxSafe.efi'

IMAGE_FILE_MACHINE_AMD64 = 0x8664
IMAGE_SUBSYSTEM_EFI_APPLICATION = 10
IMAGE_REL_AMD64_ADDR64 = 1
IMAGE_REL_AMD64_ADDR32NB = 3
IMAGE_REL_AMD64_REL32 = 4
IMAGE_REL_AMD64_REL32_1 = 5
IMAGE_REL_AMD64_REL32_2 = 6
IMAGE_REL_AMD64_REL32_3 = 7
IMAGE_REL_AMD64_REL32_4 = 8
IMAGE_REL_AMD64_REL32_5 = 9

IMAGE_SCN_CNT_CODE = 0x00000020
IMAGE_SCN_CNT_INITIALIZED_DATA = 0x00000040
IMAGE_SCN_CNT_UNINITIALIZED_DATA = 0x00000080
IMAGE_SCN_LNK_REMOVE = 0x00000800
IMAGE_SCN_MEM_DISCARDABLE = 0x02000000
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_READ = 0x40000000
IMAGE_SCN_MEM_WRITE = 0x80000000

IMAGE_BASE = 0x140000000
SEC_ALIGN = 0x1000
FILE_ALIGN = 0x200


def align_up(val, align):
    return (val + align - 1) & ~(align - 1)


def read_strtab(data, strtab_off, name_bytes):
    if name_bytes[:4] == b'\x00\x00\x00\x00':
        off = struct.unpack_from('<I', name_bytes, 4)[0]
        end = data.index(b'\x00', strtab_off + off)
        return data[strtab_off + off:end].decode('ascii', errors='replace')
    if name_bytes.startswith(b'/'):
        off = int(name_bytes[1:].rstrip(b'\x00').decode('ascii'))
        end = data.index(b'\x00', strtab_off + off)
        return data[strtab_off + off:end].decode('ascii', errors='replace')
    return name_bytes.rstrip(b'\x00').decode('ascii', errors='replace')


def pe_checksum(pe_bytes, csum_offset):
    total = 0
    n = len(pe_bytes)
    for i in range(0, n, 2):
        if i == csum_offset or i == csum_offset + 2:
            continue
        word = pe_bytes[i] | ((pe_bytes[i + 1] if i + 1 < n else 0) << 8)
        total += word
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return (total + n) & 0xFFFFFFFF


def link_coff_to_efi(obj_path: Path, efi_path: Path, entry_name: str = 'efi_main'):
    data = obj_path.read_bytes()
    mach, nsec, _ts, symtab_off, nsyms, opt_sz, _chars = struct.unpack_from('<HHIIIHH', data, 0)
    if mach != IMAGE_FILE_MACHINE_AMD64 or opt_sz != 0:
        raise RuntimeError(f'Unexpected COFF header: mach={mach:#x} opt_sz={opt_sz}')

    strtab_off = symtab_off + nsyms * 18

    # Parse COFF sections
    raw_secs = []
    sec_off = 20
    for idx in range(nsec):
        name_b, vsize, vaddr, raw_sz, raw_ptr, rel_ptr, _ln_ptr, nrel, _nln, chars = struct.unpack_from(
            '<8sIIIIIIHHI', data, sec_off + idx * 40
        )
        name = read_strtab(data, strtab_off, name_b)
        relocs = []
        for r in range(nrel):
            r_vaddr, r_sym, r_type = struct.unpack_from('<IIH', data, rel_ptr + r * 10)
            relocs.append((r_vaddr, r_sym, r_type))
        raw_secs.append({
            'index': idx + 1,  # 1-based COFF section number
            'name': name,
            'raw': bytearray(data[raw_ptr:raw_ptr + raw_sz]) if raw_ptr and raw_sz else bytearray(),
            'raw_sz': raw_sz,
            'relocs': relocs,
            'chars': chars,
        })

    # Parse COFF symbols
    syms = {}
    i = 0
    while i < nsyms:
        off = symtab_off + i * 18
        name_b, value, sec_num, sym_type, storage, naux = struct.unpack_from('<8sIhHBB', data, off)
        name = read_strtab(data, strtab_off, name_b)
        syms[i] = {
            'name': name,
            'value': value,
            'sec_num': sec_num,
            'storage': storage,
        }
        i += 1 + naux

    # Keep only non-discardable, non-remove sections with data, and merge by section name
    merged_order = []
    merged_map = {}
    sec_loc = {}  # COFF 1-based section index -> (merged_sec_dict, offset_within_merged)
    for s in raw_secs:
        if s['chars'] & (IMAGE_SCN_LNK_REMOVE | IMAGE_SCN_MEM_DISCARDABLE):
            continue
        if s['name'].startswith(('.drectve', '.llvm_addrsig', '.debug')):
            continue
        if s['raw_sz'] == 0:
            continue
        base_name = s['name'].split('$', 1)[0]
        if base_name not in merged_map:
            m = {
                'name': base_name,
                'raw': bytearray(),
                'relocs': [],
                'chars': s['chars'] & ~0x00F00000,
            }
            merged_map[base_name] = m
            merged_order.append(m)
        m = merged_map[base_name]
        # Align each sub-section to 16 bytes inside the merged section
        pad = (-len(m['raw'])) & 15
        if pad:
            m['raw'] += b'\x00' * pad
        sub_off = len(m['raw'])
        m['raw'] += s['raw']
        for r_vaddr, r_sym, r_type in s['relocs']:
            m['relocs'].append((sub_off + r_vaddr, r_sym, r_type))
        sec_loc[s['index']] = (m, sub_off)

    kept = merged_order

    # Assign RVAs to kept sections (page-aligned)
    rva = SEC_ALIGN
    for s in kept:
        s['rva'] = rva
        s['vsize'] = len(s['raw'])
        rva += align_up(max(s['vsize'], 1), SEC_ALIGN)

    def sym_rva(sym):
        m, sub_off = sec_loc[sym['sec_num']]
        return m['rva'] + sub_off + sym['value']

    # Find entry point RVA
    entry_rva = None
    for sym in syms.values():
        if sym['name'] == entry_name and sym['sec_num'] > 0:
            entry_rva = sym_rva(sym)
            break
    if entry_rva is None:
        raise RuntimeError(f'Entry symbol {entry_name!r} not found')

    # Resolve relocations and collect PE base relocations (for ADDR64)
    base_reloc_rvas = []
    for s in kept:
        for r_vaddr, r_sym, r_type in s['relocs']:
            sym = syms[r_sym]
            if sym['sec_num'] <= 0:
                raise RuntimeError(f"Unresolved external symbol '{sym['name']}' in section '{s['name']}'")
            target_rva = sym_rva(sym)
            place_rva = s['rva'] + r_vaddr
            if r_type == IMAGE_REL_AMD64_ADDR64:
                addend = struct.unpack_from('<q', s['raw'], r_vaddr)[0]
                val = IMAGE_BASE + target_rva + addend
                struct.pack_into('<Q', s['raw'], r_vaddr, val)
                base_reloc_rvas.append(place_rva)
            elif r_type == IMAGE_REL_AMD64_ADDR32NB:
                addend = struct.unpack_from('<i', s['raw'], r_vaddr)[0]
                struct.pack_into('<I', s['raw'], r_vaddr, target_rva + addend)
            elif IMAGE_REL_AMD64_REL32 <= r_type <= IMAGE_REL_AMD64_REL32_5:
                extra = r_type - IMAGE_REL_AMD64_REL32
                addend = struct.unpack_from('<i', s['raw'], r_vaddr)[0]
                disp = target_rva - (place_rva + 4 + extra) + addend
                struct.pack_into('<i', s['raw'], r_vaddr, disp)
            else:
                raise RuntimeError(f'Unsupported COFF relocation type {r_type} in {s["name"]}')

    # Build .reloc section (even if empty, UEFI loaders expect a valid table or 0 size)
    reloc_bytes = bytearray()
    if base_reloc_rvas:
        pages = {}
        for r in sorted(base_reloc_rvas):
            pages.setdefault(r & ~0xFFF, []).append(r & 0xFFF)
        for page_rva, offsets in sorted(pages.items()):
            entries = [(10 << 12) | off for off in offsets]  # IMAGE_REL_BASED_DIR64 = 10
            if len(entries) % 2 == 1:
                entries.append(0)  # pad to 4-byte boundary
            block_size = 8 + len(entries) * 2
            reloc_bytes += struct.pack('<II', page_rva, block_size)
            for e in entries:
                reloc_bytes += struct.pack('<H', e)
        kept.append({
            'name': '.reloc',
            'raw': reloc_bytes,
            'vsize': len(reloc_bytes),
            'rva': rva,
            'chars': IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_DISCARDABLE,
        })
        reloc_rva = rva
        reloc_sz = len(reloc_bytes)
        rva += align_up(reloc_sz, SEC_ALIGN)
    else:
        reloc_rva = 0
        reloc_sz = 0

    size_of_image = rva

    # DOS stub + PE headers
    dos_hdr = bytearray(0x80)
    dos_hdr[0:2] = b'MZ'
    struct.pack_into('<I', dos_hdr, 0x3C, 0x80)

    pe_off = 0x80
    num_secs = len(kept)
    opt_hdr_size = 240  # PE32+ with 16 data directories
    size_of_headers = align_up(pe_off + 24 + opt_hdr_size + num_secs * 40, FILE_ALIGN)

    # Assign raw file pointers
    file_ptr = size_of_headers
    for s in kept:
        s['raw_padded'] = bytes(s['raw']).ljust(align_up(len(s['raw']), FILE_ALIGN), b'\x00') if len(s['raw']) else b''
        s['raw_ptr'] = file_ptr if s['raw_padded'] else 0
        file_ptr += len(s['raw_padded'])

    code_size = sum(len(s['raw_padded']) for s in kept if s['chars'] & IMAGE_SCN_CNT_CODE)
    init_size = sum(len(s['raw_padded']) for s in kept if s['chars'] & IMAGE_SCN_CNT_INITIALIZED_DATA)
    text_rva = next((s['rva'] for s in kept if s['chars'] & IMAGE_SCN_CNT_CODE), SEC_ALIGN)

    # COFF File Header (20 bytes)
    coff_hdr = struct.pack(
        '<4sHHIIIHH',
        b'PE\x00\x00',
        IMAGE_FILE_MACHINE_AMD64,
        num_secs,
        0,  # TimeDateStamp (deterministic)
        0,  # PointerToSymbolTable
        0,  # NumberOfSymbols
        opt_hdr_size,
        0x0022,  # EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
    )

    # Optional Header PE32+ (112 bytes fixed + 128 bytes data directories = 240 bytes)
    opt_fixed = struct.pack(
        '<HBBIIIIIQIIHHHHHHIIIIHHQQQQII',
        0x020B,             # Magic: PE32+
        14, 0,              # Linker version
        code_size,
        init_size,
        0,                  # SizeOfUninitializedData
        entry_rva,
        text_rva,
        IMAGE_BASE,
        SEC_ALIGN,
        FILE_ALIGN,
        0, 0,               # OS version
        0, 0,               # Image version
        0, 0,               # Subsystem version
        0,                  # Win32VersionValue
        size_of_image,
        size_of_headers,
        0,                  # CheckSum (patched below)
        IMAGE_SUBSYSTEM_EFI_APPLICATION,
        0x0160,             # HIGH_ENTROPY_VA | DYNAMIC_BASE | NX_COMPAT
        0, 0, 0, 0,         # Stack/Heap reserve & commit
        0,                  # LoaderFlags
        16,                 # NumberOfRvaAndSizes
    )
    assert len(opt_fixed) == 112

    dirs = bytearray(16 * 8)
    if reloc_sz:
        struct.pack_into('<II', dirs, 5 * 8, reloc_rva, reloc_sz)  # Base Relocation Table

    sec_hdrs = bytearray()
    for s in kept:
        name8 = s['name'].encode('ascii')[:8].ljust(8, b'\x00')
        # Clear COFF-only alignment flags in PE section characteristics
        schars = s['chars'] & ~0x00F00000
        sec_hdrs += struct.pack(
            '<8sIIIIIIHHI',
            name8,
            s['vsize'],
            s['rva'],
            len(s['raw_padded']),
            s['raw_ptr'],
            0, 0, 0, 0,
            schars,
        )

    out = bytearray(dos_hdr + coff_hdr + opt_fixed + dirs + sec_hdrs)
    out = out.ljust(size_of_headers, b'\x00')
    for s in kept:
        out += s['raw_padded']

    csum_off = pe_off + 24 + 64
    struct.pack_into('<I', out, csum_off, pe_checksum(out, csum_off))
    efi_path.write_bytes(out)
    print(f'Built {efi_path} ({len(out)} B, entry={entry_rva:#x}, sections={[s["name"] for s in kept]}, base_relocs={len(base_reloc_rvas)})')


def main():
    cmd = [
        'clang',
        '-target', 'x86_64-unknown-windows',
        '-ffreestanding',
        '-fno-stack-protector',
        '-mno-stack-arg-probe',
        '-mno-red-zone',
        '-fno-unwind-tables',
        '-fno-asynchronous-unwind-tables',
        '-fshort-wchar',
        '-fno-builtin',
        '-O2',
        '-Wall', '-Wextra', '-Werror',
        '-c', str(SRC),
        '-o', str(OBJ),
    ]
    subprocess.run(cmd, check=True)
    link_coff_to_efi(OBJ, EFI)


if __name__ == '__main__':
    main()
