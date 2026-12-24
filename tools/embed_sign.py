#!/usr/bin/env python3
import sys

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read()
with open(dst, "w", encoding="ascii") as out:
    out.write('#include "sign_embed.h"\n')
    out.write("const unsigned char sign_embed[] = {\n")
    for i in range(0, len(data), 20):
        chunk = data[i : i + 20]
        out.write("".join("%d," % b for b in chunk))
        out.write("\n")
    out.write("};\n")
    out.write("const unsigned int sign_embed_len = %d;\n" % len(data))
