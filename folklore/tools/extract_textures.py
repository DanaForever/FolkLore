#!/usr/bin/env python3
"""Extracts every texture from Folklore's archives (USRDIR/bin/{etc,model,mt}.bin_)
and, with --installed, from the game's installed data (the paid packs among
it), without playing: each one is written once, as a DDS named the way the
renderer's texture dump names it (<key>_<width>x<height>_<BC1|BC2|BC3>.dds), so
a file made from it and put in textures\\replace replaces that texture in game.

    python extract_textures.py <game dir> <output folder> [--installed <folder>] [--png kind,kind,...]

<game dir> is the disc dump (the folder with PS3_GAME). --installed is the
game's folder in hdd0 (hdd0\\game\\BCUS98147, the one with USRDIR): every file
under its USRDIR\\bin is read after the disc, so a texture found on both keeps
the disc's kind. The output folder gets one sub-folder per kind of texture
(see KINDS) and index.csv: key, kind, size, format, mips, how many copies the
archives hold, and the names they have there (installed files are named
hdd0:<path>). --png also writes each texture of the given kinds (or "all") as
an RGBA PNG under <output>/png/<kind>/ (needs Pillow; a cube map as one PNG a
face), for an upscaler. Run it again into the same folder after a change: the
kind folders then hold what index.csv lists, and a file an earlier run wrote
there that this run did not is moved to <output>/_replaced/.

How the textures are stored: the archives are listed by their .fht_ files
(40 bytes an entry: a 32-byte name, then size and offset, big-endian). Most
entries are .bi5_ containers (a header of total size, count, offset table,
name table of 24-byte names, data start; big-endian) whose sub-files include
DDS textures; .dds_ entries are single textures and .vtg_ entries hold the
textures of effects. The installed data uses the same containers (the paid
packs' are named .edat but are not encrypted; the copies the game makes at
first start end in .bi5_~). Every texture has a DDS header written with
big-endian words: its tag reads " SDD" (or "vtx_" in .vtg_ files). The data
after the 128-byte header is the DXT1/DXT3/DXT5 data with its mips exactly as
the game hands it to the graphics chip. Where the header's size word holds
124, the levels follow one another; where it holds the data's size, the
levels down to the first whose shorter side is 1 each take a multiple of 128
bytes (stored_levels), and the DDS written here has them packed. The key is
computed from the data as rsx_live_draw.c computes it from guest memory
(texture_content_hash over texture_source_span, which is the packed size,
then ld_texture_replace_key; the channel remap is always 0xAAE4 for these).

Every DDS header on the disc is a 2D DXT texture (none is uncompressed; fonts
are DXT pictures too), but an area's reflection cube is kept as six of them
(CUBE_FACES) that the game binds as one cube map: it puts the six faces' data
one after another, as stored, and binds the cube with one level. Such a set is
written as one cube DDS (<key>_<w>x<h>_<BC1>_cube.dds, kind "cube") keyed
like that. Checked against eight texture dumps from the running game (seven
places, the title screen and the Faery Realm with the Cloak of Twilight among
them): all 313 DXT textures in them, 3 cube maps among them (one of faces with
mips), were found with their keys. LMap524's faces come in two sizes; that set
is left as flat textures (and said so) until a dump there shows how it is bound.

What is not found here: textures the game makes while it runs (render
targets, movie frames), the PS3 system pictures (save icons, PIC1.PNG), and
19 sub-files of mt.bin_'s mt162.bi5_: the archive gives that container 22 MB
of the 38 MB its header names, so they are not on the disc.
"""
import csv
import os
import re
import struct
import sys

ARCHIVES = ("etc", "model", "mt")
TAGS = ((b" SDD", ">"), (b"vtx_", ">"), (b"DDS ", "<"))
FOURCC = {"DXT1": ("BC1", 0x86, 8), "DXT3": ("BC2", 0x87, 16), "DXT5": ("BC3", 0x88, 16)}
REMAP = 0xAAE4
CONTAINERS = (".bi5_", ".bi5_~", ".edat")
CUBE_FACES = ("cube_right", "cube_left", "cube_top", "cube_under", "cube_front", "cube_back")   # +X -X +Y -Y +Z -Z
KINDS = ("world", "character", "comic", "ui", "effect", "normal", "specular",
         "lightmap", "ramp", "cube", "font", "other")
MASK = (1 << 64) - 1
PRIME = 1099511628211


def content_hash(data):
    """texture_content_hash: four FNV-style lanes over 32-byte blocks, the tail
    bytes one by one, then the length."""
    span = len(data)
    a, b, c, d = 1469598103934665603, 0x9E3779B97F4A7C15, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9
    blocks = span // 32
    words = struct.unpack_from("<%dQ" % (blocks * 4), data, 0) if blocks else ()
    for i in range(0, len(words), 4):
        a = ((a ^ words[i]) * PRIME) & MASK
        b = ((b ^ words[i + 1]) * PRIME) & MASK
        c = ((c ^ words[i + 2]) * PRIME) & MASK
        d = ((d ^ words[i + 3]) * PRIME) & MASK
    value = (a ^ (b * 31) ^ (c * 961) ^ (d * 29791)) & MASK
    for byte in data[blocks * 32:]:
        value = ((value ^ byte) * PRIME) & MASK
    return ((value ^ span) * PRIME) & MASK


def replace_key(content, guest_format, width, height, remap, cube):
    """ld_texture_replace_key: the content hash mixed with format, size, remap
    and cube flag (splitmix64's finaliser)."""
    key = content ^ ((guest_format & 0xFF) << 56) ^ (width << 36) ^ (height << 20) ^ (remap << 2) ^ (1 if cube else 0)
    key &= MASK
    key ^= key >> 30
    key = (key * 0xBF58476D1CE4E5B9) & MASK
    key ^= key >> 27
    key = (key * 0x94D049BB133111EB) & MASK
    return key ^ (key >> 31)


def read_index(bin_folder, archive):
    with open(os.path.join(bin_folder, archive + ".fht_"), "rb") as source:
        data = source.read()
    entries = []
    for at in range(0, len(data) - 39, 40):
        name = data[at:at + 32].split(b"\0")[0].decode("latin-1")
        size, offset = struct.unpack(">II", data[at + 32:at + 40])
        entries.append((name, size, offset))
    return entries


def installed_files(folder):
    """Every file under the installed game's USRDIR\\bin, as (path, name with
    forward slashes as in the archives), in a fixed order. The folder may be
    the game's folder, its USRDIR or USRDIR\\bin."""
    for bin_folder in (os.path.join(folder, "USRDIR", "bin"), os.path.join(folder, "bin"), folder):
        if os.path.isdir(bin_folder):
            break
    files = []
    for root, folders, names in os.walk(bin_folder):
        folders.sort()
        for name in sorted(names):
            path = os.path.join(root, name)
            files.append((path, os.path.relpath(path, bin_folder).replace(os.sep, "/")))
    return files


def sub_files(blob):
    """The sub-files of a .bi5_ container: (start, end, name), or [] if it is not one."""
    if len(blob) < 20:
        return []
    total, count, table, names, data_start = struct.unpack(">5I", blob[:20])
    if not (0 < count < 100000 and table + 4 * count <= len(blob) and names + 24 * count <= data_start <= len(blob)):
        return []
    starts = struct.unpack_from(">%dI" % count, blob, table)
    ends = list(starts[1:]) + [min(total, len(blob))]
    return [(starts[i], ends[i], blob[names + 24 * i:names + 24 * (i + 1)].split(b"\0")[0].decode("latin-1"))
            for i in range(count)]


def part_name(blob, parts, at):
    """The name of the sub-file that holds offset at; when that sub-file is a
    .bi5_ container itself (LChr000, LChr009 hold such), the inner one's name."""
    for start, end, name in parts:
        if start <= at < end:
            if at == start or blob[start:start + 4] in (b" SDD", b"vtx_", b"DDS "):
                return name
            inner = sub_files(blob[start:end])
            return (part_name(blob[start:end], inner, at - start) if inner else "") or name
    return ""


def dds_header(header, order):
    word = lambda at: struct.unpack_from(order + "I", header, at)[0]
    flags, height, width, mips, pixel_size, pixel_flags = word(8), word(12), word(16), word(28), word(76), word(80)
    if (flags & 0x1007) != 0x1007 or pixel_size != 32 or not (1 <= width <= 4096 and 1 <= height <= 4096):
        return None
    fourcc = header[84:88][::-1] if order == ">" else header[84:88]
    fourcc = fourcc.decode("latin-1") if pixel_flags & 4 else ""
    if fourcc not in FOURCC or word(112) & 0x200:   # only DXT 2D textures (no cube maps in these files)
        return None
    return width, height, (max(1, mips) if flags & 0x20000 else 1), fourcc, word(4)


def level_sizes(width, height, mips, block):
    sizes = []
    for _ in range(mips):
        sizes.append(((width + 3) // 4) * ((height + 3) // 4) * block)
        if width == 1 and height == 1:
            break
        width, height = max(1, width // 2), max(1, height // 2)
    return sizes


def data_size(width, height, mips, block):
    """The levels' size packed: what texture_source_span hashes."""
    return sum(level_sizes(width, height, mips, block))


def stored_levels(width, height, mips, block, size_word):
    """Where each level is in the stored data, and the data's stored size. A
    size word of 124 (or the packed size) means the levels follow one another.
    A larger one is the stored size of the other layout: the levels down to
    the first whose shorter side is 1 each take a multiple of 128 bytes, the
    levels after it (only the longer side still halving) follow one another."""
    sizes = level_sizes(width, height, mips, block)
    packed = sum(sizes)
    if size_word in (124, packed) or size_word < packed:
        starts = [sum(sizes[:i]) for i in range(len(sizes))]
        return starts, sizes, packed
    padded, side = 1, min(width, height)
    while side > 1:
        padded += 1
        side //= 2
    starts, at = [], 0
    for index, size in enumerate(sizes):
        starts.append(at)
        at += -(-size // 128) * 128 if index < padded else size
    return starts, sizes, at


def kind_of(name, where, width, height):
    """What a texture is, from its name and where it is kept. The artists'
    suffixes: _c colour, _n / N / NM normal map, _s / S / SP specular; LM...
    lightmaps; cube_* the faces of an area's reflection cube; tone* ramps.
    Normal maps named otherwise are found by their colour (looks_normal)."""
    lower = name.lower()
    if min(width, height) <= 16 or lower.startswith("tone") or "fresnel" in lower:
        return "ramp"
    if "font" in lower:
        return "font"
    if re.match(r"LM\d", name):
        return "lightmap"
    if lower.startswith("cube_"):
        return "cube"   # a face of an area's reflection cube found without the five others
    if re.search(r"(_n\d*|N|NM)$", name) or "normal" in lower:
        return "normal"
    if re.search(r"(_s\d*|S|SP|[Ss]pecular)$", name) and not name.startswith("tk_"):
        return "specular"
    if re.match(r"(map|trace)\d+$", name):
        return "ui"   # an area's map picture and the mask over it
    top = where.split("/")[0]
    if where.endswith(".vtg_") or top == "vfx":
        return "effect"
    if top == "cmc":
        return "comic"
    if top in ("menu_tex", "tuto", "etc", "dc", "rtd", "talk", "ltxt", "lsubm", "cg") or where.startswith(("LSys", "lang_tex")):
        return "ui"
    if re.match(r"(mt\d|LMap|map\d)", where):
        return "world"
    if re.match(r"(LCm|LCh|LCv)", where) or top == "lch":
        return "character"
    return "other"


def looks_normal(path, image_module):
    """A tangent-space normal map: blue near the top, red and green near the middle."""
    with image_module.open(path) as image:
        small = image.convert("RGB").resize((32, 32))
    pixels = list(small.getdata())
    red, green, blue = (sum(p[c] for p in pixels) / len(pixels) for c in range(3))
    return blue > 200 and abs(red - 128) < 32 and abs(green - 128) < 32


def dds_file(width, height, mips, fourcc, data, cube=False):
    """A standard DDS; a cube map holds its six faces one after another, each
    with all its levels."""
    block = FOURCC[fourcc][2]
    flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000 | (0x20000 if mips > 1 else 0)
    caps = 0x1000 | (0x400008 if mips > 1 else 0) | (0x8 if cube else 0)
    header = struct.pack("<4s7I44x", b"DDS ", 124, flags, height, width,
                         ((width + 3) // 4) * ((height + 3) // 4) * block, 0, mips)
    header += struct.pack("<2I4s5I", 32, 4, fourcc.encode(), 0, 0, 0, 0, 0)
    header += struct.pack("<5I", caps, 0xFE00 if cube else 0, 0, 0, 0)
    assert len(header) == 128
    return header + data


class Catalogue:
    """The textures found so far, one file each in <output>/<kind>/."""

    def __init__(self, output, image_module):
        self.output, self.image = output, image_module
        self.found, self.order, self.copies = {}, [], 0

    def scan(self, blob, entry, source):
        """Every texture in one archive entry or installed file; source names
        where it is kept in index.csv (an archive, or hdd0). The six faces of
        a reflection cube (CUBE_FACES, in one container) are one cube map: the
        game binds them as that, never one by one."""
        parts = sub_files(blob) if entry.endswith(CONTAINERS) else []
        found = []
        for tag, byte_order in TAGS:
            at = blob.find(tag)
            while at >= 0:
                described = dds_header(blob[at:at + 128], byte_order) if at + 128 <= len(blob) else None
                if not described:
                    at = blob.find(tag, at + 4)
                    continue
                width, height, mips, fourcc, size_word = described
                starts, sizes, stored_size = stored_levels(width, height, mips, FOURCC[fourcc][2], size_word)
                stored = blob[at + 128:at + 128 + stored_size]
                if len(stored) >= max(sum(sizes), starts[-1] + sizes[-1]):
                    name = part_name(blob, parts, at)
                    if not name:
                        base = entry.rsplit("/", 1)[-1].rsplit(".", 1)[0]
                        name = base if entry.endswith(".dds_") else "%s@%X" % (base, at)
                    levels = [stored[start:start + size] for start, size in zip(starts, sizes)]
                    found.append((name, width, height, mips, fourcc, stored, levels))
                at = blob.find(tag, at + 128)
        faces = {}
        for texture in found:
            if texture[0] in CUBE_FACES:
                faces.setdefault(texture[0], texture)
        cube = [faces.get(name) for name in CUBE_FACES]
        if all(cube) and len({(face[1], face[2], face[4]) for face in cube}) == 1:
            self.cube(cube, entry, source)
            found = [texture for texture in found if not any(texture is face for face in cube)]
        elif all(cube):
            # Faces of different sizes (LMap524): which size the game binds is not
            # known without a dump of that area, so they stay flat textures.
            print("  %s:%s: cube faces of different sizes (%s), left as flat textures" % (
                source, entry, ", ".join("%dx%d" % (face[1], face[2]) for face in cube)), flush=True)
        for name, width, height, mips, fourcc, stored, levels in found:
            guest_format = FOURCC[fourcc][1]
            # texture_source_span: the packed size, read from where the data starts.
            hashed = stored[:sum(len(level) for level in levels)]
            key = "%016X" % replace_key(content_hash(hashed), guest_format, width, height, REMAP, 0)
            self.copies += 1
            texture = self.found.get(key)
            if texture is None:
                texture = self.add(key, width, height, len(levels), fourcc, b"".join(levels),
                                   kind_of(name, entry, width, height))
            texture["names"].append("%s:%s/%s" % (source, entry, name))

    def cube(self, faces, entry, source):
        """A cube map from its six faces. The game puts the faces' stored data
        one after another and binds the cube with one level, so the renderer
        hashes six base levels' worth from the start of that (texture_source_span;
        with faces that have mips, that runs into the faces' lower levels)."""
        width, height, fourcc = faces[0][1], faces[0][2], faces[0][4]
        guest_format = FOURCC[fourcc][1]
        hashed = b"".join(face[5] for face in faces)[:6 * len(faces[0][6][0])]
        key = "%016X" % replace_key(content_hash(hashed), guest_format, width, height, REMAP, 1)
        self.copies += 1
        texture = self.found.get(key)
        if texture is None:
            mips = min(len(face[6]) for face in faces)   # the levels every face has
            data = b"".join(b"".join(face[6][:mips]) for face in faces)
            texture = self.add(key, width, height, mips, fourcc, data, "cube", cube=True)
        texture["names"].append("%s:%s/cube_*" % (source, entry))

    def add(self, key, width, height, mips, fourcc, data, kind, cube=False):
        tag_name = FOURCC[fourcc][0]
        texture = self.found[key] = dict(key=key, width=width, height=height, mips=mips, fourcc=fourcc,
                                         tag=tag_name + ("_cube" if cube else ""), names=[], kind=kind)
        self.order.append(key)
        file_name = "%s_%dx%d_%s.dds" % (key, width, height, texture["tag"])
        scratch = os.path.join(self.output, file_name)
        os.makedirs(self.output, exist_ok=True)
        with open(scratch, "wb") as target:
            target.write(dds_file(width, height, mips, fourcc, data, cube))
        if self.image and kind in ("world", "character", "other") and looks_normal(scratch, self.image):
            texture["kind"] = "normal"
        folder = os.path.join(self.output, texture["kind"])
        os.makedirs(folder, exist_ok=True)
        path = os.path.join(folder, file_name)
        os.replace(scratch, path)
        # An earlier run may have put it in another kind's folder: move that one
        # out of the way so each texture is in one folder only.
        for other in KINDS:
            stale = os.path.join(self.output, other, file_name)
            if other != texture["kind"] and os.path.exists(stale):
                os.makedirs(os.path.join(self.output, "_replaced"), exist_ok=True)
                os.replace(stale, os.path.join(self.output, "_replaced", file_name))
        texture["path"] = path
        return texture


def main():
    args = sys.argv[1:]
    png_kinds = set()
    if "--png" in args:
        at = args.index("--png")
        value = args[at + 1] if at + 1 < len(args) else ""
        del args[at:at + 2]
        png_kinds = set(value.split(",")) if value and not value.startswith("--") else set()
        if "all" in png_kinds:
            png_kinds = set(KINDS)
        if not png_kinds or png_kinds - set(KINDS):
            sys.exit("--png wants kinds from %s, or all; not %r" % (", ".join(KINDS), value))
    installed = None
    if "--installed" in args:
        at = args.index("--installed")
        installed = args[at + 1] if at + 1 < len(args) else ""
        del args[at:at + 2]
        if not os.path.isdir(installed):
            sys.exit("--installed: no folder " + repr(installed))
    if len(args) != 2:
        sys.exit(__doc__)
    game, output = args
    bin_folder = os.path.join(game, "PS3_GAME", "USRDIR", "bin")
    if not os.path.isfile(os.path.join(bin_folder, "etc.fht_")):
        sys.exit("no USRDIR\\bin\\etc.fht_ in " + game)
    try:
        from PIL import Image   # finds normal maps by their colour; needed for --png
    except ImportError:
        Image = None
        if png_kinds:
            sys.exit("--png needs Pillow (pip install pillow)")
        print("Pillow is not installed: normal maps are found by their names only")

    catalogue = Catalogue(output, Image)
    for archive in ARCHIVES:
        with open(os.path.join(bin_folder, archive + ".bin_"), "rb") as source:
            for entry, size, offset in read_index(bin_folder, archive):
                source.seek(offset)
                catalogue.scan(source.read(size), entry, archive)
        print("read %s.bin_: %d textures so far, %d different" % (archive, catalogue.copies, len(catalogue.found)),
              flush=True)
    if installed:
        files = installed_files(installed)
        for path, entry in files:
            with open(path, "rb") as source:
                catalogue.scan(source.read(), entry, "hdd0")
        print("read %d installed files: %d textures so far, %d different" % (len(files), catalogue.copies,
                                                                            len(catalogue.found)), flush=True)

    found, order = catalogue.found, catalogue.order
    os.makedirs(output, exist_ok=True)
    with open(os.path.join(output, "index.csv"), "w", newline="", encoding="utf-8") as target:
        writer = csv.writer(target)
        writer.writerow(["key", "kind", "width", "height", "format", "mips", "copies", "file", "names"])
        for key in order:
            t = found[key]
            names = list(dict.fromkeys(t["names"]))
            writer.writerow([key, t["kind"], t["width"], t["height"], t["tag"], t["mips"], len(t["names"]),
                             os.path.relpath(t["path"], output), " ".join(names[:8]) + (" ..." if len(names) > 8 else "")])
    # The kind folders hold what index.csv lists and nothing else: a file an
    # earlier run wrote that this one did not is moved to _replaced.
    listed = {os.path.normcase(found[key]["path"]) for key in order}
    moved = 0
    for kind in KINDS + ("sky",):
        folder = os.path.join(output, kind)
        for file_name in sorted(os.listdir(folder)) if os.path.isdir(folder) else ():
            path = os.path.join(folder, file_name)
            if file_name.endswith(".dds") and os.path.normcase(path) not in listed:
                os.makedirs(os.path.join(output, "_replaced"), exist_ok=True)
                os.replace(path, os.path.join(output, "_replaced", file_name))
                moved += 1
        if os.path.isdir(folder) and not os.listdir(folder):
            os.rmdir(folder)
    counts = {}
    for key in order:
        counts[found[key]["kind"]] = counts.get(found[key]["kind"], 0) + 1
    print("different textures: %d (of %d in the archives)" % (len(found), catalogue.copies))
    for kind in KINDS:
        if counts.get(kind):
            print("  %-10s %5d" % (kind, counts[kind]))
    if moved:
        print("moved to _replaced (written by an earlier run, not found now): %d" % moved)

    if png_kinds:
        import io
        written = 0
        for key in order:
            t = found[key]
            if t["kind"] not in png_kinds:
                continue
            folder = os.path.join(output, "png", t["kind"])
            os.makedirs(folder, exist_ok=True)
            base = os.path.join(folder, os.path.basename(t["path"])[:-4])
            if t["tag"].endswith("_cube"):   # one PNG a face, named after it
                with open(t["path"], "rb") as source:
                    data = source.read()[128:]
                face = len(data) // 6
                for index, face_name in enumerate(CUBE_FACES):
                    flat = dds_file(t["width"], t["height"], t["mips"], t["fourcc"], data[index * face:(index + 1) * face])
                    with Image.open(io.BytesIO(flat)) as image:
                        image.convert("RGBA").save("%s_%s.png" % (base, face_name[5:]), compress_level=1)
            else:
                with Image.open(t["path"]) as image:
                    image.convert("RGBA").save(base + ".png", compress_level=1)
            written += 1
        print("textures written as PNG: %d" % written)
    # Like the kind folders, png/<kind> holds the PNGs of what index.csv lists
    # under that kind and nothing else (an upscaler is fed from there).
    expected = set()
    for key in order:
        t = found[key]
        base = os.path.basename(t["path"])[:-4]
        names = ["%s_%s.png" % (base, face[5:]) for face in CUBE_FACES] if t["tag"].endswith("_cube") else [base + ".png"]
        expected.update(os.path.normcase(os.path.join(output, "png", t["kind"], name)) for name in names)
    stale = 0
    for kind in KINDS + ("sky",):
        folder = os.path.join(output, "png", kind)
        for file_name in sorted(os.listdir(folder)) if os.path.isdir(folder) else ():
            path = os.path.join(folder, file_name)
            if file_name.endswith(".png") and os.path.normcase(path) not in expected:
                os.makedirs(os.path.join(output, "_replaced", "png"), exist_ok=True)
                os.replace(path, os.path.join(output, "_replaced", "png", file_name))
                stale += 1
    if stale:
        print("PNG files moved to _replaced/png (no longer listed under their kind): %d" % stale)


if __name__ == "__main__":
    main()
