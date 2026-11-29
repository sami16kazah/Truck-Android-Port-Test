"""PE image loading for the static recompiler.

Loads a 32-bit PE, relocates it to the guest base chosen in modules.py and
exposes the mapped image bytes, sections, exports, imports and relocations.
The runtime loader (runtime/src/loader.c) performs the exact same relocation
on the user's copy of the binary, so data and translated code always agree.
"""
import hashlib
import struct

import pefile


class Section:
    def __init__(self, name, va, vsize, chars):
        self.name = name
        self.va = va          # absolute guest address
        self.vsize = vsize
        self.chars = chars

    @property
    def end(self):
        return self.va + self.vsize

    @property
    def is_code(self):
        return bool(self.chars & 0x20000000) or self.name == ".text"

    def contains(self, a):
        return self.va <= a < self.end


class Import:
    def __init__(self, dll, name, ordinal, slot):
        self.dll = dll.lower()
        self.name = name          # str or None
        self.ordinal = ordinal    # int or None
        self.slot = slot          # absolute guest address of the IAT slot

    @property
    def symbol(self):
        return self.name if self.name else "#%d" % self.ordinal

    @property
    def key(self):
        """(name, ordinal) as the runtime loader will see them"""
        return (None if self.ordinal is not None else self.name, self.ordinal)


class Image:
    def __init__(self, path, name, base):
        self.path = path
        self.name = name.lower()
        raw = open(path, "rb").read()
        self.sha1 = hashlib.sha1(raw).hexdigest()
        pe = pefile.PE(data=raw)
        self.pref_base = pe.OPTIONAL_HEADER.ImageBase
        self.base = base
        self.has_relocs = hasattr(pe, "DIRECTORY_ENTRY_BASERELOC")
        if base != self.pref_base and not self.has_relocs:
            raise ValueError("%s has no relocations and cannot be rebased" % name)
        self.size = pe.OPTIONAL_HEADER.SizeOfImage
        self.entry = base + pe.OPTIONAL_HEADER.AddressOfEntryPoint
        self.is_dll = bool(pe.FILE_HEADER.Characteristics & 0x2000)

        # map headers + sections
        img = bytearray(self.size)
        hdr = pe.OPTIONAL_HEADER.SizeOfHeaders
        img[:hdr] = raw[:hdr]
        self.sections = []
        for s in pe.sections:
            name_s = s.Name.rstrip(b"\0").decode("latin1")
            data = s.get_data()
            n = min(len(data), s.SizeOfRawData, self.size - s.VirtualAddress)
            img[s.VirtualAddress:s.VirtualAddress + n] = data[:n]
            vsize = s.Misc_VirtualSize or s.SizeOfRawData
            self.sections.append(Section(name_s, base + s.VirtualAddress, vsize, s.Characteristics))

        # relocations: list of absolute guest addresses of HIGHLOW fixups
        self.reloc_sites = set()
        delta = (base - self.pref_base) & 0xFFFFFFFF
        if self.has_relocs:
            for blk in pe.DIRECTORY_ENTRY_BASERELOC:
                for e in blk.entries:
                    if e.type == 3:  # IMAGE_REL_BASED_HIGHLOW
                        rva = e.rva
                        v = struct.unpack_from("<I", img, rva)[0]
                        struct.pack_into("<I", img, rva, (v + delta) & 0xFFFFFFFF)
                        self.reloc_sites.add(base + rva)
                    elif e.type != 0:
                        raise ValueError("unsupported reloc type %d in %s" % (e.type, name))
        self.mem = bytes(img)

        # exports
        self.exports = {}      # name -> addr
        self.export_ords = {}  # ordinal -> addr
        if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
            for s in pe.DIRECTORY_ENTRY_EXPORT.symbols:
                a = base + s.address
                if s.name:
                    self.exports[s.name.decode("latin1")] = a
                self.export_ords[s.ordinal] = a

        # imports
        self.imports = []
        if hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
            for d in pe.DIRECTORY_ENTRY_IMPORT:
                dll = d.dll.decode("latin1")
                for s in d.imports:
                    slot = base + (s.address - self.pref_base)
                    by_ord = getattr(s, "import_by_ordinal", False) or not s.name
                    self.imports.append(Import(dll, s.name.decode("latin1") if s.name else None,
                                               s.ordinal if by_ord else None, slot))
        self.import_by_slot = {i.slot: i for i in self.imports}

    # ---- memory access on the relocated image ----
    def contains(self, a):
        return self.base <= a < self.base + self.size

    def read(self, a, n):
        o = a - self.base
        if o < 0 or o + n > self.size:
            return None
        return self.mem[o:o + n]

    def u32(self, a):
        b = self.read(a, 4)
        return None if b is None else struct.unpack("<I", b)[0]

    def u8(self, a):
        b = self.read(a, 1)
        return None if b is None else b[0]

    def code_sections(self):
        return [s for s in self.sections if s.is_code]

    def in_code(self, a):
        return any(s.contains(a) for s in self.code_sections())

    def section_of(self, a):
        for s in self.sections:
            if s.contains(a):
                return s
        return None
