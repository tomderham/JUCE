#!/usr/bin/env python3
"""Rewrites juce_UnicodeGenerated.cpp, as upstream's generate_unicode_blob.py makes it, to look
characters up in a compact constant table, rather than one unpacked into 6.5 MB of memory.

Run it once after taking a new juce_UnicodeGenerated.cpp from upstream:
    extras/Unicode/compact_unicode_table.py modules/juce_graphics/unicode/juce_UnicodeGenerated.cpp
"""
import re
import sys
import zlib

PAGE = 256
CODEPOINTS = 0x110000


def rows(values, per_line=32):
    return "\n".join("        " + ",".join(map(str, values[i:i + per_line])) + ","
                     for i in range(0, len(values), per_line))


def main(path):
    with open(path, encoding="ascii", newline="") as f:
        source = f.read()

    start = source.index("class UnicodeDataTable")
    end = source.index("class BreakPairTable")
    old = source[start:end]
    if "compressedData[]" not in old:
        sys.exit("No compressed table in " + path)

    size = int(re.search(r"uncompressedSize = (\d+)", old)[1])
    blob = old[old.index("compressedData[]"):]
    data = zlib.decompress(bytes(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2})\b", blob)))
    assert len(data) == size and size % 4 == 0 and size // 4 <= CODEPOINTS

    # Characters past the end of upstream's table have the default entry, as they had
    table = [data[i:i + 4] for i in range(0, size, 4)]
    table += [bytes(4)] * (CODEPOINTS - len(table))

    entries = list(dict.fromkeys(table))
    number = {e: i for i, e in enumerate(entries)}
    values = [number[e] for e in table]
    split = [tuple(values[i:i + PAGE]) for i in range(0, CODEPOINTS, PAGE)]
    pages = list(dict.fromkeys(split))
    page_number = {p: i for i, p in enumerate(pages)}
    assert len(entries) <= 256 and len(pages) <= 256

    def entry(e):
        return ("        { (LineBreakType) %d, (EastAsianWidthType) %d, (VerticalTransformType) %d, (EmojiType) %d }," % tuple(e))

    new = f"""class UnicodeDataTable
{{
public:
    UnicodeDataTable() = delete;

    // The table is constant data, in pages of {PAGE} characters, the same ones stored once: nothing is
    // unpacked or allocated. Made by extras/Unicode/compact_unicode_table.py
    static UnicodeEntry getDataForCodepoint (uint32_t codepoint)
    {{
        if (codepoint >= {hex(CODEPOINTS)})
        {{
            jassertfalse;
            return {{}};
        }}

        return entries[pages[pageForCodepoint[codepoint / {PAGE}]][codepoint % {PAGE}]];
    }}

private:
    static constexpr UnicodeEntry entries[]
    {{
{chr(10).join(entry(e) for e in entries)}
    }};

    static constexpr uint8_t pageForCodepoint[]
    {{
{rows([page_number[p] for p in split])}
    }};

    static constexpr uint8_t pages[][{PAGE}]
    {{
{chr(10).join("        {" + chr(10) + rows(p) + chr(10) + "        }," for p in pages)}
    }};
}};

"""
    if "\r\n" in source:
        new = new.replace("\n", "\r\n")

    with open(path, "w", encoding="ascii", newline="") as f:
        f.write(source[:start] + new + source[end:])

    print(f"{len(entries)} entries, {len(pages)} pages: {len(entries) * 4 + len(pages) * PAGE + CODEPOINTS // PAGE} bytes")


main(sys.argv[1])
