"""Check the compiled Cover Flow page and its layout against the shared app screen."""
import struct
import sys
from pathlib import Path


def records(path):
    blob = path.read_bytes()
    version, header_size, sections = struct.unpack_from("<III", blob)
    assert version == 3 and header_size <= len(blob)
    result = {}
    for section in range(sections):
        raw_tag, count, _, table = struct.unpack_from("<4sIII", blob, 12 + section * 16)
        tag = raw_tag[::-1].decode("ascii")
        for index in range(count):
            rid, offset, length = struct.unpack_from("<III", blob, table + index * 12)
            start = header_size + offset
            assert (tag, rid) not in result and start + length <= len(blob)
            result[tag, rid] = blob[start:start + length]
    return result


def word(payload, offset):
    return struct.unpack_from("<I", payload, offset)[0]


def check(page, standard, combined):
    original_ids = {rid for _, rid in standard}
    assert original_ids.isdisjoint(rid for _, rid in page)
    screen, layout = 0x0DAE0002, 0x0DAE0001
    assert word(page["SCRN", screen], 4) == screen
    assert page["SCST", screen] == standard["SCST", 0x0DAD8002]
    assert ("CEVT", screen) in page and ("SEVT", layout) in page
    layouts = page["SLst", screen]
    assert word(layouts, 16) == word(layouts, 20) == layout
    use = page["SUse", layout]
    template = word(use, 32)
    assert word(page["TMLT", template], 8) == template
    assert ("TEVT", word(use, 40)) in page
    view = page["View", template]
    assert word(view, 8) == word(view, 80)
    assert ("View", word(view, 164)) in page
    for payload in page.values():
        for rid in original_ids:
            assert struct.pack("<I", rid) not in payload, "reference to shared app resource"
    assert combined == {**standard, **page}, "host DB must preserve both page templates byte for byte"
    print(f"PASS: {len(page)} unique Music screen records, layout and view references resolved")


if __name__ == "__main__":
    check(*(records(Path(arg)) for arg in sys.argv[1:]))
