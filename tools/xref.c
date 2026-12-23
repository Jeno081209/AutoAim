// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// xref.c — 离线定位"ADRP+ADD/LDR 常量引用"指向某地址的代码点（只读）。
//
// 用途：PIE 里对 .rodata/.data 的引用通常是 adrp+add，不产生重定位，
// 无法用 .rela.dyn 找到调用者；这里按指令语义反算。
//
// 用法: xref <so> <textlen_hex> <target_hex> [<target_hex> ...]
// 输出: 每个命中打印  "REF 0x<target> at 0x<pc> (<add|ldr>)"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

static int64_t sext(uint64_t v, int bits) {
    uint64_t m = 1ULL << (bits - 1);
    return (int64_t)((v ^ m) - m);
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s so textlen target...\n", argv[0]); return 2; }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    struct stat st;
    if (fstat(fd, &st) != 0) { perror("fstat"); return 1; }
    size_t fsz = (size_t)st.st_size;
    const uint8_t *base = mmap(NULL, fsz, PROT_READ, MAP_PRIVATE, fd, 0);
    if (base == MAP_FAILED) { perror("mmap"); return 1; }
    uint64_t textlen = strtoull(argv[2], NULL, 0);
    if (textlen > fsz) textlen = fsz;
    int nt = argc - 3;
    uint64_t *t = calloc((size_t)nt, sizeof(uint64_t));
    long *hits = calloc((size_t)nt, sizeof(long));
    for (int i = 0; i < nt; i++) t[i] = strtoull(argv[3 + i], NULL, 0);

    const uint32_t *w = (const uint32_t *)base;
    size_t n = textlen / 4;
    for (size_t i = 0; i < n; i++) {
        uint32_t ins = w[i];
        if ((ins & 0x9F000000u) != 0x90000000u) continue;  // ADRP
        uint64_t pc = (uint64_t)i * 4;
        uint64_t immlo = (ins >> 29) & 0x3u;
        uint64_t immhi = (ins >> 5) & 0x7FFFFu;
        int64_t imm = (int64_t)((immhi << 2) | immlo);
        imm = sext((uint64_t)imm, 21);
        uint64_t page = (pc & ~0xFFFULL) + ((uint64_t)imm << 12);
        unsigned rd = ins & 0x1Fu;
        for (size_t k = 1; k <= 5 && i + k < n; k++) {
            uint32_t ins2 = w[i + k];
            // ADD (immediate, 64-bit): 1001 0001 00 imm12 Rn Rd
            if ((ins2 & 0xFF800000u) == 0x91000000u) {
                unsigned rn = (ins2 >> 5) & 0x1Fu;
                if (rn != rd) continue;
                uint64_t imm12 = (ins2 >> 10) & 0xFFFu;
                uint64_t dst = page + imm12;
                for (int j = 0; j < nt; j++)
                    if (dst == t[j]) { hits[j]++; printf("REF 0x%llx at 0x%llx (add)\n",
                        (unsigned long long)dst, (unsigned long long)pc); }
            }
            // LDR (immediate, 64-bit, unsigned): 1111 1001 01 imm12 Rn Rt
            if ((ins2 & 0xFFC00000u) == 0xF9400000u) {
                unsigned rn = (ins2 >> 5) & 0x1Fu;
                if (rn != rd) continue;
                uint64_t imm12 = (ins2 >> 10) & 0xFFFu;
                uint64_t dst = page + imm12 * 8;
                for (int j = 0; j < nt; j++)
                    if (dst == t[j]) { hits[j]++; printf("REF 0x%llx at 0x%llx (ldr)\n",
                        (unsigned long long)dst, (unsigned long long)pc); }
            }
        }
    }
    for (int j = 0; j < nt; j++)
        fprintf(stderr, "0x%llx: %ld 处引用\n", (unsigned long long)t[j], hits[j]);
    return 0;
}
