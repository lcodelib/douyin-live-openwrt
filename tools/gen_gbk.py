#!/usr/bin/env python3
import sys

out_c = sys.argv[1]
out_h = sys.argv[2]

cps = []
his = []
los = []
for cp in range(0x80, 0x10000):
    try:
        raw = chr(cp).encode("gbk")
    except UnicodeEncodeError:
        continue
    if len(raw) == 1:
        cps.append(cp)
        his.append(raw[0])
        los.append(0)
    elif len(raw) == 2:
        cps.append(cp)
        his.append(raw[0])
        los.append(raw[1])

def fmt(values, width, per_line):
    lines = []
    for i in range(0, len(values), per_line):
        chunk = values[i:i + per_line]
        lines.append("    " + ", ".join(f"0x{v:0{width}X}" for v in chunk) + ",")
    return "\n".join(lines)

with open(out_h, "w", encoding="utf-8") as f:
    f.write("#ifndef DOUYIN_GBK_TABLE_H\n#define DOUYIN_GBK_TABLE_H\n\n")
    f.write("int utf8_to_gbk(const char *in, unsigned char *out, int out_n);\n\n")
    f.write("#endif\n")

with open(out_c, "w", encoding="utf-8") as f:
    f.write('#include "gbk_table.h"\n\n')
    f.write("#include <stddef.h>\n\n")
    f.write(f"static const unsigned short gbk_cp[{len(cps)}] = {{\n{fmt(cps, 4, 12)}\n}};\n")
    f.write(f"static const unsigned char gbk_hi[{len(cps)}] = {{\n{fmt(his, 2, 16)}\n}};\n")
    f.write(f"static const unsigned char gbk_lo[{len(cps)}] = {{\n{fmt(los, 2, 16)}\n}};\n")
    f.write(f"static const int gbk_count = {len(cps)};\n\n")
    f.write("""static int utf8_next(const unsigned char *s, unsigned *cp, int *adv) {
    unsigned char c = s[0];
    unsigned v;
    int n;
    int i;
    if (c < 0x80) {
        *cp = c;
        *adv = 1;
        return 0;
    }
    if ((c & 0xE0) == 0xC0) {
        n = 2;
        v = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3;
        v = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4;
        v = c & 0x07;
    } else {
        return -1;
    }
    for (i = 1; i < n; i++) {
        if (s[i] == 0 || (s[i] & 0xC0) != 0x80) {
            return -1;
        }
        v = (v << 6) | (s[i] & 0x3F);
    }
    *cp = v;
    *adv = n;
    return 0;
}

static int gbk_find(unsigned cp, unsigned char *hi, unsigned char *lo) {
    int lo_i = 0;
    int hi_i = gbk_count - 1;
    while (lo_i <= hi_i) {
        int mid = (lo_i + hi_i) / 2;
        if (gbk_cp[mid] == cp) {
            *hi = gbk_hi[mid];
            *lo = gbk_lo[mid];
            return 0;
        }
        if (gbk_cp[mid] < cp) {
            lo_i = mid + 1;
        } else {
            hi_i = mid - 1;
        }
    }
    return -1;
}

int utf8_to_gbk(const char *in, unsigned char *out, int out_n) {
    const unsigned char *s = (const unsigned char *)(in ? in : "");
    int used = 0;
    while (*s && used + 1 < out_n) {
        unsigned cp = 0;
        int adv = 1;
        unsigned char hi = 0;
        unsigned char lo = 0;
        if (utf8_next(s, &cp, &adv) != 0) {
            s++;
            continue;
        }
        s += adv;
        if (cp < 0x80) {
            out[used++] = (unsigned char)cp;
            continue;
        }
        if (gbk_find(cp, &hi, &lo) != 0) {
            continue;
        }
        if (lo == 0) {
            out[used++] = hi;
        } else if (used + 2 < out_n) {
            out[used++] = hi;
            out[used++] = lo;
        } else {
            break;
        }
    }
    if (out_n > 0) {
        out[used] = 0;
    }
    return used;
}
""")
print(f"gbk entries {len(cps)}")
