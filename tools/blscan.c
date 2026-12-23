// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// 扫 .text 里指向指定地址的 BL 调用点（离线、只读）
// 用法: blscan <so> <textlen_hex> <target_hex> [<target_hex> ...]
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

static uint64_t sext26(uint32_t imm26) {
    int64_t v = (int64_t)(imm26 << 6) >> 6;  /* sign extend 26 bits */
    return (uint64_t)(v * 4);
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s so textlen target...\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen"); return 1; }
    uint64_t textlen = strtoull(argv[2], NULL, 0);
    int ntargets = argc - 3;
    uint64_t *targets = calloc(ntargets, sizeof(uint64_t));
    long *hits = calloc(ntargets, sizeof(long));
    for (int i = 0; i < ntargets; i++) targets[i] = strtoull(argv[3 + i], NULL, 0);

    size_t bufn = 1 << 20;
    uint32_t *buf = malloc(bufn);
    uint64_t off = 0, carry = 0;
    /* 以字为单位读，保证 BL 不跨缓冲 */
    while (off < textlen) {
        size_t want = (size_t)((textlen - off) < bufn ? (textlen - off) : bufn);
        size_t got = fread(buf, 1, want, f);
        if (got < 4) break;
        size_t words = got / 4;
        for (size_t i = 0; i < words; i++) {
            uint32_t w = buf[i];
            if ((w & 0xFC000000u) != 0x94000000u) continue;
            uint64_t pc = off + i * 4;
            uint64_t dst = pc + sext26(w & 0x03FFFFFFu);
            for (int t = 0; t < ntargets; t++) {
                if (dst == targets[t]) { hits[t]++; printf("BL to 0x%llx from 0x%llx\n", (unsigned long long)dst, (unsigned long long)pc); }
            }
        }
        off += words * 4;
        if (got % 4) { /* 理论上不会发生 */ }
        carry += words;
    }
    for (int t = 0; t < ntargets; t++)
        fprintf(stderr, "0x%llx: %ld 个直接 BL 调用点\n", (unsigned long long)targets[t], hits[t]);
    return 0;
}
