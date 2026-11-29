"""The SW0317 update's containers, shared by scripts/extract_firmware.py (the build) and scripts/unpack_firmware.py
(firmware/extracted, for research and the QEMU emulator). Only reads bytes: nothing from the image is run."""
import ctypes, struct, sys, zlib


def outer_parts(data):
    """The update file's members (svp.bin, os.bin, app-pkg.bin, ...): headers at 0x200, 0x400, 0x600, 0x800."""
    parts = {}
    for h in (0x200, 0x400, 0x600, 0x800):
        off = struct.unpack_from("<I", data, h + 4)[0]
        size = struct.unpack_from("<I", data, h + 0x28)[0]
        parts[data[h + 8:h + 40].split(b"\0")[0].decode()] = data[off:off + size]
    return parts


def os_items(osdata):
    """os.bin's items (uImage, dtbs, targetfs.bin, mbr.bin, ...): headers from 0x100, 0x80 apart."""
    items = {}
    for h in range(0x100, 0x600, 0x80):
        name = osdata[h:h + 32].split(b"\0")[0].decode()
        off, size = struct.unpack_from("<II", osdata, h + 32)
        if name:
            items[name] = osdata[off:off + size]
    return items


def unpack_lzop(data):
    """Decode the kernel's lzop stream; its header is not accepted by the lzop command."""
    lib = ctypes.CDLL("liblzo2.so.2")
    fn = lib.lzo1x_decompress_safe
    fn.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t), ctypes.c_void_p]
    p = 9
    def get(fmt):
        nonlocal p
        v = struct.unpack_from(fmt, data, p)[0]
        p += struct.calcsize(fmt)
        return v
    get(">H"); get(">H"); get(">H"); get(">B"); get(">B")
    flags = get(">I")
    if flags & 0x800:
        sys.exit("unexpected lzop filter")
    get(">I"); get(">I"); get(">I")
    name_len = get(">B")
    p += name_len
    get(">I")
    result = bytearray()
    while True:
        usize = get(">I")
        if usize == 0:
            return bytes(result)
        csize = get(">I")
        if not 0 < csize <= usize <= 1 << 26:
            sys.exit("bad lzop block")
        adler = get(">I") if flags & 1 else None
        if flags & 0x100: get(">I")
        if flags & 2 and csize < usize: get(">I")
        if flags & 0x200 and csize < usize: get(">I")
        body = data[p:p + csize]
        p += csize
        if csize == usize:
            plain = body
        else:
            dest = ctypes.create_string_buffer(usize)
            n = ctypes.c_size_t(usize)
            if fn(body, csize, dest, ctypes.byref(n), None) != 0 or n.value != usize:
                sys.exit("LZO block failed")
            plain = dest.raw
        if adler is not None and zlib.adler32(plain) != adler:
            sys.exit("LZO checksum failed")
        result += plain


def kernel(uimage):
    """The plain kernel image from the uImage (its LZO stream starts after the boot wrapper)."""
    return unpack_lzop(uimage[uimage.find(b"\x89LZO\0\r\n\x1a\n", 0x2800):])
