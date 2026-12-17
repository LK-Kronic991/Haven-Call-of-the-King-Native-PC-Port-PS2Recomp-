// haven-local: GS local memory addressing (block swizzles) shared by the GPU renderer's C++ side.
// Verified against GSMem's readers/writers for every storage mode (probe.cpp).
#pragma once
#include <cstdint>
#include "haven_gs_tables.h"

namespace HavenGsAddr
{
    // Layout classes: which swizzle table a storage mode uses.
    enum Layout : uint8_t { L32 = 0, LZ32, L16, L16S, LZ16, LZ16S, L8, L4 };

    struct Format
    {
        uint8_t layout;   // Layout
        uint8_t elemBits; // element size in the table (32/16/8/4)
        uint8_t bits;     // bits the pixel occupies (24 for CT24/Z24, 8/4 for the H modes)
        uint8_t shift;    // bit position of the pixel inside its element
        bool valid;
    };

    inline Format format(uint32_t psm)
    {
        switch (psm)
        {
        case 0x00: return {L32, 32, 32, 0, true};   // CT32
        case 0x01: return {L32, 32, 24, 0, true};   // CT24
        case 0x02: return {L16, 16, 16, 0, true};   // CT16
        case 0x0A: return {L16S, 16, 16, 0, true};  // CT16S
        case 0x13: return {L8, 8, 8, 0, true};      // T8
        case 0x14: return {L4, 4, 4, 0, true};      // T4
        case 0x1B: return {L32, 32, 8, 24, true};   // T8H
        case 0x24: return {L32, 32, 4, 24, true};   // T4HL
        case 0x2C: return {L32, 32, 4, 28, true};   // T4HH
        case 0x30: return {LZ32, 32, 32, 0, true};  // Z32
        case 0x31: return {LZ32, 32, 24, 0, true};  // Z24
        case 0x32: return {LZ16, 16, 16, 0, true};  // Z16
        case 0x3A: return {LZ16S, 16, 16, 0, true}; // Z16S
        default: return {L32, 32, 32, 0, false};
        }
    }

    // Element index (in units of the layout's element size) of pixel (x, y).
    inline uint32_t element(uint8_t layout, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        uint32_t pw, ph, bwid, bhei, perBlock;
        const uint16_t *blk, *pix;
        switch (layout)
        {
        case L32: pw = 64; ph = 32; bwid = 8; bhei = 8; perBlock = 64; blk = kBlkCT32; pix = kPixCT32; break;
        case LZ32: pw = 64; ph = 32; bwid = 8; bhei = 8; perBlock = 64; blk = kBlkZ32; pix = kPixZ32; break;
        case L16: pw = 64; ph = 64; bwid = 16; bhei = 8; perBlock = 128; blk = kBlkCT16; pix = kPixCT16; break;
        case L16S: pw = 64; ph = 64; bwid = 16; bhei = 8; perBlock = 128; blk = kBlkCT16S; pix = kPixCT16S; break;
        case LZ16: pw = 64; ph = 64; bwid = 16; bhei = 8; perBlock = 128; blk = kBlkZ16; pix = kPixZ16; break;
        case LZ16S: pw = 64; ph = 64; bwid = 16; bhei = 8; perBlock = 128; blk = kBlkZ16S; pix = kPixZ16S; break;
        case L8: pw = 128; ph = 64; bwid = 16; bhei = 16; perBlock = 256; blk = kBlkT8; pix = kPixT8; break;
        default: pw = 128; ph = 128; bwid = 32; bhei = 16; perBlock = 512; blk = kBlkT4; pix = kPixT4; break;
        }
        const uint32_t pagesPerRow = (bw * 64u) / pw;
        const uint32_t page = (y / ph) * pagesPerRow + (x / pw);
        const uint32_t px = x % pw, py = y % ph;
        const uint32_t blocksPerRow = pw / bwid;
        const uint32_t block = (bp + page * 32u + blk[(py / bhei) * blocksPerRow + px / bwid]) & 16383u;
        return block * perBlock + pix[(py % bhei) * bwid + px % bwid];
    }

    // Bit address of the pixel's first bit in the 4 MB memory.
    inline uint32_t bitAddress(const Format &f, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        return element(f.layout, bp, bw, x, y) * f.elemBits + f.shift;
    }

    inline uint32_t read(const uint8_t *vram, uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        const Format f = format(psm);
        const uint32_t bit = bitAddress(f, bp, bw, x, y);
        uint32_t word;
        __builtin_memcpy(&word, vram + ((bit >> 5) << 2), 4);
        const uint32_t v = word >> (bit & 31u);
        return f.bits == 32 ? v : (v & ((1u << f.bits) - 1u));
    }

    inline void write(uint8_t *vram, uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
    {
        const Format f = format(psm);
        const uint32_t bit = bitAddress(f, bp, bw, x, y);
        uint32_t word;
        __builtin_memcpy(&word, vram + ((bit >> 5) << 2), 4);
        const uint32_t mask = (f.bits == 32 ? 0xFFFFFFFFu : ((1u << f.bits) - 1u)) << (bit & 31u);
        word = (word & ~mask) | ((value << (bit & 31u)) & mask);
        __builtin_memcpy(vram + ((bit >> 5) << 2), &word, 4);
    }
}
