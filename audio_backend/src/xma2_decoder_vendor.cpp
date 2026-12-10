// Self-contained XMA2 (WMA Pro 512-sample MDCT) Decoder
#include "codec_internal.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <intrin.h>
#include <new>
#include <vector>

// =============================================================================
// SECTION 2: Self-Contained XMA2 Decoder (Codec 5: WMA Pro 512-sample MDCT)
// =============================================================================
#pragma warning(push)
#pragma warning(disable: 4305 4244 4267 4100 4456)

namespace pc_compat::audio::detail::xma2 {








static const uint16_t critical_freq[] = {
     100,   200,    300,    400,    510,    630,    770,
     920,  1080,   1270,   1480,   1720,   2000,   2320,
    2700,  3150,   3700,   4400,   5300,   6400,   7700,
    9500, 12000,  15500,  20675,  28575,  41375,  63875,
};



#define HUFF_SCALE_SIZE    121
#define HUFF_SCALE_MAXBITS  19
static const uint8_t scale_table[HUFF_SCALE_SIZE][2] = {
    {  58,  5 }, {  64,  6 }, {  66,  7 }, {  65,  7 }, {  62,  5 },
    {  63,  6 }, {  68,  9 }, {  69, 10 }, {  54, 15 }, {  19, 19 },
    {  20, 19 }, {  21, 19 }, {  22, 19 }, {  23, 19 }, {  24, 19 },
    {  25, 19 }, {  26, 19 }, {  27, 19 }, {  28, 19 }, {  29, 19 },
    {  30, 19 }, {  31, 19 }, {  32, 19 }, {  33, 19 }, {  34, 19 },
    {  17, 19 }, {  36, 19 }, {  37, 19 }, {  38, 19 }, {  39, 19 },
    {  40, 19 }, {  41, 19 }, {  42, 19 }, {  43, 19 }, {  44, 19 },
    {  45, 19 }, {  46, 19 }, {  47, 19 }, {  48, 19 }, {  49, 19 },
    {  50, 19 }, {  51, 19 }, {  52, 19 }, {  15, 19 }, {  16, 19 },
    {  14, 19 }, {  13, 19 }, {  12, 19 }, {  11, 19 }, {  10, 19 },
    {   0, 19 }, {   9, 19 }, {   8, 19 }, {   7, 19 }, {   6, 19 },
    {   5, 19 }, {   4, 19 }, {  55, 13 }, {  70, 13 }, {   3, 19 },
    {   2, 19 }, {   1, 19 }, {  35, 19 }, {  71, 19 }, {  72, 19 },
    {  73, 19 }, {  74, 19 }, {  75, 19 }, {  76, 19 }, {  77, 19 },
    {  78, 19 }, {  79, 19 }, {  80, 19 }, {  81, 19 }, {  82, 19 },
    {  83, 19 }, {  84, 19 }, {  85, 19 }, {  86, 19 }, {  87, 19 },
    {  88, 19 }, {  89, 19 }, {  90, 19 }, {  91, 19 }, {  92, 19 },
    {  93, 19 }, {  94, 19 }, {  95, 19 }, {  96, 19 }, {  97, 19 },
    {  98, 19 }, {  99, 19 }, { 100, 19 }, { 101, 19 }, { 102, 19 },
    { 103, 19 }, { 104, 19 }, { 105, 19 }, { 106, 19 }, { 107, 19 },
    { 108, 19 }, { 109, 19 }, { 110, 19 }, { 111, 19 }, { 112, 19 },
    { 113, 19 }, { 114, 19 }, { 115, 19 }, { 116, 19 }, { 117, 19 },
    { 118, 19 }, { 119, 19 }, { 120, 19 }, {  18, 18 }, {  53, 16 },
    {  56, 11 }, {  57,  8 }, {  67,  7 }, {  61,  3 }, {  59,  2 },
    {  60,  1 },
};




#define HUFF_SCALE_RL_SIZE    120
#define HUFF_SCALE_RL_MAXBITS  21
static const uint8_t scale_rl_table[HUFF_SCALE_RL_SIZE][2] = {
    { 103,  7 }, {  80, 11 }, {  60, 11 }, {  18, 10 }, {  56, 10 },
    {  21, 12 }, {  90, 12 }, {  58, 11 }, {  27, 11 }, {  69, 12 },
    {  84, 15 }, {  48, 15 }, {  86, 14 }, {  47, 13 }, {  19, 10 },
    {  32,  9 }, {  78,  6 }, {   5,  5 }, {  28,  4 }, {  53,  5 },
    {   9,  7 }, {  31,  8 }, {  38,  8 }, {  10,  7 }, {  88, 11 },
    {  25, 12 }, { 105, 12 }, { 118, 11 }, {  23, 12 }, {  82, 14 },
    {  98, 16 }, { 110, 16 }, { 108, 15 }, {  93, 13 }, {  68, 10 },
    {  72, 12 }, {  97, 12 }, {  81, 12 }, {  42, 12 }, {  64,  8 },
    {   4,  4 }, {   1,  2 }, {   7,  6 }, {  14,  7 }, {   0,  9 },
    {  55,  9 }, {  61,  9 }, { 117, 10 }, {  24, 12 }, {  44, 12 },
    {  67, 12 }, {  70, 16 }, {  99, 18 }, {  96, 21 }, {  95, 21 },
    {   2, 21 }, {  77, 21 }, {  52, 21 }, { 111, 21 }, { 102, 20 },
    { 101, 17 }, {  46, 15 }, {  73, 15 }, { 109, 15 }, {  51, 14 },
    {  92, 14 }, {  30,  7 }, {  11,  7 }, {  66,  7 }, {  15,  8 },
    {  16,  8 }, { 116,  9 }, {  65,  9 }, {  57, 10 }, {  59, 10 },
    { 115,  9 }, {  12,  7 }, {  35,  9 }, {  17,  9 }, {  41,  9 },
    {  20, 11 }, {  91, 11 }, {  26, 12 }, {  75, 15 }, {  45, 15 },
    { 107, 14 }, {  83, 14 }, { 100, 15 }, {  89, 15 }, {  43, 11 },
    {  62,  9 }, {  37,  9 }, { 104,  8 }, {   6,  5 }, {  39,  8 },
    {  40,  9 }, {  34,  9 }, {  79,  7 }, {   8,  6 }, {  63,  6 },
    {  87, 12 }, {  94, 14 }, {  49, 14 }, {  50, 13 }, {  22, 11 },
    { 119, 10 }, {  33,  9 }, {  36,  9 }, { 113, 11 }, { 106, 12 },
    { 112, 13 }, {  71, 15 }, {  85, 15 }, {  74, 14 }, {  76, 10 },
    { 114,  7 }, {  29,  5 }, {  54,  6 }, {  13,  6 }, {   3,  2 },
};


static const uint8_t scale_rl_run[HUFF_SCALE_RL_SIZE] = {
     0,  0,  0,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9,
    10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,  0,  1,  2,  3,
     4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22,
    23, 24,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16,
    17, 18, 19, 20, 21, 22, 23, 24,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10,
     0,  1,  0,  1,  0,  1,
};

static const uint8_t scale_rl_level[HUFF_SCALE_RL_SIZE] = {
     0,  0,  1,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,
     2,  2,  2,  2,  2,  2,  2,  2,  2,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,
     3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  4,  4,  4,  4,
     4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
     4,  4,  5,  5,  5,  5,  5,  5,  5,  5,  5,  5,  5,  5,  5,  5,  5,  5,  5,
     5,  5,  5,  5,  5,  5,  5,  5,  6,  6,  6,  6,  6,  6,  6,  6,  6,  6,  6,
     7,  7,  8,  8,  9,  9,
};




#define HUFF_COEF0_SIZE    272
#define HUFF_COEF0_MAXBITS  21
static const uint8_t coef0_lens[HUFF_COEF0_SIZE] = {
     2,  9, 14, 14, 13, 12, 13, 14, 15, 15, 12, 10, 10, 10, 13, 14, 15, 15, 12,
    11, 13, 14, 14, 13, 15, 15, 14, 12, 12,  8, 10, 10, 15, 15, 14, 13, 14, 14,
    13, 15, 20, 20, 19, 21, 21, 20, 19, 17, 17, 18, 18, 15, 15, 13, 12, 14, 15,
    15, 14, 15, 15, 12, 11,  6,  7,  8,  9, 13, 13, 13, 14, 14, 11, 10,  7,  8,
    14, 14, 14, 14, 12, 13, 13, 12, 12, 12, 11,  9, 13, 14, 14, 12, 11, 11, 11,
     9,  8,  7, 14, 15, 15, 14, 14, 12, 13, 15, 16, 17, 17, 14, 12, 12, 12, 15,
    15, 14, 14, 14, 13, 13,  9,  9, 11, 11, 10,  7,  6, 13, 15, 15, 14, 14, 14,
    13, 14, 15, 15, 13, 14, 14, 14, 14, 10,  9, 10, 10, 11, 11, 10,  8,  9, 13,
    14, 14, 12, 11, 14, 15, 15, 13, 12, 14, 14, 14, 14, 13, 14, 14,  3,  5,  8,
    10, 10, 15, 15, 14, 14, 16, 16, 15, 12, 11, 11, 11,  7,  8,  8,  9, 12, 13,
    13, 12, 14, 15, 15, 13, 10, 11, 11, 13, 14, 14, 13, 14, 14, 11, 10, 13, 15,
    15, 14, 12, 11,  4,  6,  6,  8, 12, 12, 12, 13, 13, 12, 13, 13, 14, 14, 13,
    13, 13,  9,  7,  9, 11, 14, 14, 13, 14, 14, 13, 10,  8,  7,  5,  9, 12, 13,
    14, 15, 15, 12, 12, 10, 14, 14, 13, 12, 13, 14, 14, 12, 13, 13, 12, 12, 12,
     9,  7,  6,  3,  4,  4,
};

static const uint16_t coef0_syms[HUFF_COEF0_SIZE] = {
      2,  25, 111,  94,  69,  58,  87,  93, 136, 135,  59,  37,  34,  36,  82,
    182, 120, 138, 195,  45, 168, 216, 178,  86, 140, 219, 186, 162, 239,  18,
    156,  35, 127, 236, 109,  85, 180, 253,  88, 147, 268, 264, 256, 266, 270,
    262, 260, 248, 246, 252, 258, 137, 189, 230,  64, 179, 146, 208, 101, 118,
    238, 163,  46,   9, 153,   0,  26, 247, 169,  76, 202, 131, 194,  38,  13,
     19, 132, 106, 191,  97,  65, 198,  77,  62,  66, 164,  48,  27,  81, 183,
    102,  60,  47,  49, 159, 227,  20,  14, 112, 263, 144, 217, 104,  63,  79,
    209, 269, 250, 254, 203, 241, 196,  61, 220, 148, 124, 185, 100,  80,  78,
    193,  28,  50, 235,  41,   1,  10, 171, 226, 150, 103, 114, 115, 170, 105,
    211, 149, 249, 108, 188, 107, 255, 231, 155,  42,  40,  55, 160,  39,  21,
     29, 215, 234, 184, 228,  51, 116, 142, 145, 172, 165, 181, 130, 113, 117,
     89, 128, 204,   3,   7, 154, 157,  43, 141, 265, 133, 225, 271, 244, 221,
     74,  54,  56,  52,  15, 222,  22,  30,  83, 199, 173,  73, 123, 210, 143,
    175,  44,  53, 237, 174, 139, 134, 110, 218, 129, 161, 213, 177, 267, 151,
    125,  67, 223,   5,  11, 192,  23, 214, 243, 166, 200, 176,  68, 224, 187,
    257, 261, 232,  96, 251,  31,  16,  32,  57, 207, 121,  91, 126, 119,  99,
    158,  24, 212,   8,  33,  70,  92, 205, 240, 242,  75, 197, 233, 259, 190,
     98,  71, 201, 122, 206,  72,  90,  95,  84, 167, 245, 229,  17,  12,   4,
    152,   6,
};


#define HUFF_COEF1_SIZE    244
#define HUFF_COEF1_MAXBITS  22
static const uint8_t coef1_table[HUFF_COEF1_SIZE][2] = {
    {   2,  2 }, {   3,  3 }, { 102,  3 }, {   4,  4 }, { 148,  6 },
    { 134,  9 }, { 171, 10 }, {  18, 10 }, {  11,  8 }, { 159,  8 },
    {  14,  9 }, { 156, 14 }, { 235, 15 }, {  61, 15 }, {  38, 13 },
    { 153, 13 }, {  48, 14 }, {  49, 14 }, {  23, 11 }, { 203, 13 },
    { 208, 19 }, { 204, 19 }, { 129, 18 }, {  94, 17 }, {  87, 16 },
    {  62, 15 }, { 174, 15 }, { 147, 15 }, {  29, 12 }, { 191, 12 },
    {  64, 15 }, {  65, 15 }, { 146, 14 }, { 164, 13 }, { 142,  5 },
    { 132,  4 }, { 103,  5 }, { 154,  7 }, { 165,  9 }, { 181, 11 },
    { 109, 12 }, {  30, 12 }, {  86, 16 }, {  92, 16 }, { 239, 15 },
    { 138, 14 }, {  39, 13 }, {  50, 14 }, { 115, 15 }, { 238, 21 },
    { 228, 21 }, { 236, 21 }, { 222, 21 }, { 216, 20 }, { 226, 20 },
    { 196, 18 }, { 192, 17 }, { 120, 16 }, { 221, 14 }, {  51, 14 },
    {  24, 11 }, { 143,  8 }, {   7,  6 }, {   9,  7 }, { 152, 10 },
    { 136, 12 }, { 160, 12 }, { 241, 15 }, {  66, 15 }, { 168, 14 },
    { 219, 14 }, { 113, 14 }, { 193, 12 }, {  19, 10 }, { 173, 10 },
    { 105,  8 }, { 149,  9 }, {  15,  9 }, { 205, 13 }, { 207, 13 },
    { 125, 17 }, { 190, 17 }, { 182, 16 }, {  68, 15 }, {  70, 15 },
    {  67, 15 }, { 137, 13 }, {  31, 12 }, { 223, 14 }, { 116, 15 },
    { 210, 19 }, { 220, 19 }, { 198, 18 }, { 126, 17 }, {  88, 16 },
    {  41, 13 }, {  25, 11 }, {  40, 13 }, {  73, 15 }, { 243, 15 },
    {  53, 14 }, { 195, 12 }, { 183, 11 }, { 225, 14 }, {  52, 14 },
    {  71, 15 }, { 121, 16 }, {  89, 16 }, { 170, 14 }, {  55, 14 },
    {  69, 15 }, {  83, 15 }, { 209, 13 }, { 108, 11 }, {  32, 12 },
    {  54, 14 }, { 122, 16 }, { 184, 16 }, { 176, 15 }, {  42, 13 },
    {  12,  8 }, { 161,  8 }, {   6,  5 }, { 167,  9 }, { 106,  9 },
    {  20, 10 }, { 145, 12 }, { 111, 13 }, {  43, 13 }, {  26, 11 },
    { 175, 10 }, { 107, 10 }, {  34, 12 }, {  33, 12 }, { 197, 12 },
    {  74, 15 }, { 128, 17 }, { 232, 20 }, { 212, 20 }, { 224, 19 },
    { 202, 18 }, {  90, 16 }, {  57, 14 }, { 227, 14 }, {  97, 16 },
    {  93, 16 }, { 140, 15 }, { 185, 11 }, {  27, 11 }, {  16,  9 },
    { 158, 11 }, { 211, 13 }, {  56, 14 }, { 117, 15 }, {  72, 15 },
    { 166, 13 }, {  91, 16 }, {  95, 16 }, {  80, 15 }, { 101, 16 },
    { 194, 17 }, { 127, 17 }, {  82, 15 }, {  21, 10 }, { 144, 10 },
    { 177, 10 }, { 151,  6 }, {  10,  7 }, { 157,  7 }, {   8,  6 },
    {   5,  4 }, {  13,  8 }, {   0,  9 }, { 213, 13 }, {  46, 13 },
    { 199, 12 }, {  35, 12 }, { 162, 12 }, { 135, 10 }, { 169,  9 },
    {  45, 13 }, {  59, 14 }, { 114, 14 }, {  44, 13 }, { 188, 16 },
    { 186, 16 }, {  75, 15 }, {  79, 15 }, { 118, 15 }, { 187, 11 },
    { 112, 13 }, { 139, 14 }, { 178, 15 }, {  81, 15 }, { 110, 12 },
    {  28, 11 }, { 163,  8 }, { 133,  6 }, { 104,  6 }, {  17,  9 },
    {  22, 10 }, { 229, 14 }, { 172, 14 }, { 217, 13 }, { 201, 12 },
    {  36, 12 }, { 218, 20 }, { 242, 22 }, { 240, 22 }, { 234, 21 },
    { 230, 19 }, { 206, 18 }, { 200, 18 }, { 214, 18 }, { 130, 17 },
    { 131, 17 }, { 141, 15 }, {  84, 15 }, {  76, 15 }, { 215, 13 },
    {  58, 14 }, { 231, 14 }, { 233, 14 }, { 180, 15 }, {  77, 15 },
    {  37, 12 }, { 189, 11 }, { 179, 10 }, { 155, 10 }, {  47, 13 },
    {  96, 16 }, {  99, 16 }, { 119, 15 }, {  63, 14 }, { 237, 14 },
    {  78, 15 }, {  85, 15 }, {  60, 14 }, {  98, 16 }, { 100, 16 },
    { 124, 16 }, { 123, 16 }, { 150, 11 }, {   1,  7 },
};


static const uint16_t coef0_run[HUFF_COEF0_SIZE] = {
      0,   0,   0,   1,   2,   3,   4,   5,   6,   7,   8,   9,  10,  11,
     12,  13,  14,  15,  16,  17,  18,  19,  20,  21,  22,  23,  24,  25,
     26,  27,  28,  29,  30,  31,  32,  33,  34,  35,  36,  37,  38,  39,
     40,  41,  42,  43,  44,  45,  46,  47,  48,  49,  50,  51,  52,  53,
     54,  55,  56,  57,  58,  59,  60,  61,  62,  63,  64,  65,  66,  67,
     68,  69,  70,  71,  72,  73,  74,  75,  76,  77,  78,  79,  80,  81,
     82,  83,  84,  85,  86,  87,  88,  89,  90,  91,  92,  93,  94,  95,
     96,  97,  98,  99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109,
    110, 111, 112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 123,
    124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137,
    138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 149,   0,   1,
      2,   3,   4,   5,   6,   7,   8,   9,  10,  11,  12,  13,  14,  15,
     16,  17,  18,  19,  20,  21,  22,  23,  24,  25,  26,  27,  28,  29,
     30,  31,  32,  33,  34,  35,  36,  37,  38,  39,   0,   1,   2,   3,
      4,   5,   6,   7,   8,   9,  10,  11,  12,  13,  14,  15,  16,  17,
     18,  19,   0,   1,   2,   3,   4,   5,   6,   7,   8,   9,   0,   1,
      2,   3,   4,   0,   1,   0,   1,   0,   1,   0,   1,   0,   1,   0,
      1,   0,   1,   0,   1,   0,   1,   0,   1,   0,   1,   0,   1,   0,
      1,   0,   1,   0,   1,   0,   1,   0,   1,   0,   1,   0,   1,   0,
      1,   0,   1,   0,   1,   0,
};

static const float coef0_level[HUFF_COEF0_SIZE] = {
      0,   0,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   2,   2,
      2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,
      2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,
      2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   3,   3,   3,   3,
      3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,
      3,   3,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   5,   5,
      5,   5,   5,   6,   6,   7,   7,   8,   8,   9,   9,  10,  10,  11,
     11,  12,  12,  13,  13,  14,  14,  15,  15,  16,  16,  17,  17,  18,
     18,  19,  19,  20,  20,  21,  21,  22,  22,  23,  23,  24,  24,  25,
     25,  26,  26,  27,  27,  28,
};


static const uint16_t coef1_run[HUFF_COEF1_SIZE] = {
     0,  0,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33,
    34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51,
    52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69,
    70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87,
    88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99,  0,  1,  2,  3,  4,  5,
     6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
    24, 25, 26, 27, 28, 29,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  0,  1,
     2,  3,  4,  5,  0,  1,  2,  0,  1,  2,  0,  1,  2,  0,  1,  0,  1,  0,
     1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,
     1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,
     1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,
     1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,  1,  0,
     1,  0,  1,  0,  1,  0,  1,  0,  0,  0,
};

static const float coef1_level[HUFF_COEF1_SIZE] = {
     0,  0,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  2,  2,  2,  2,  2,  2,
     2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,
     2,  2,  2,  2,  2,  2,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  4,  4,
     4,  4,  4,  4,  5,  5,  5,  6,  6,  6,  7,  7,  7,  8,  8,  9,  9, 10,
    10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16, 17, 17, 18, 18, 19,
    19, 20, 20, 21, 21, 22, 22, 23, 23, 24, 24, 25, 25, 26, 26, 27, 27, 28,
    28, 29, 29, 30, 30, 31, 31, 32, 32, 33, 33, 34, 34, 35, 35, 36, 36, 37,
    37, 38, 38, 39, 39, 40, 40, 41, 41, 42, 42, 43, 43, 44, 44, 45, 45, 46,
    46, 47, 47, 48, 48, 49, 49, 50, 51, 52,
};




#define HUFF_VEC4_SIZE    127
#define HUFF_VEC4_MAXBITS  14
static const uint8_t vec4_lens[HUFF_VEC4_SIZE] = {
     1,  6,  8, 10, 10, 10, 10,  8,  8, 10, 10,  9,  8,  8,  9, 12, 12, 11,
    12, 12, 11,  9,  9,  8,  8,  9,  9,  8,  8,  9,  9, 12, 12, 12, 14, 14,
    13, 11, 11,  9,  8,  9,  9, 11, 11, 10,  9,  8,  6,  6,  6,  6,  6,  6,
    11, 11, 10, 11, 11, 10, 10, 11, 11,  9,  7,  6,  7,  7,  6,  6,  6,  5,
     7, 11, 11, 10,  9,  8,  6,  9,  9, 10, 10,  9,  8,  8,  6,  6,  6,  8,
     8,  9, 12, 12, 11, 10,  8,  8,  8, 10, 10, 10, 10,  9,  9,  8, 10, 11,
    11,  9,  8,  8,  8,  9,  9, 10, 11, 12, 12,  9,  9,  9,  8,  8,  7,  7,
     7,
};


static const uint16_t vec4_syms[HUFF_VEC4_SIZE] = {
        0,  4370,   275,  8195,  4146, 12545,  8225,   290,  4625,   515,
       20,  8706,  8210,  4355,  4131, 16385,  5121,  8961,   321,  1041,
       51,  4641,   546,  4610,   530,   513,  8451,  4385,  4130,    33,
     8211,     5,    66,  4161,  1281,    81,     6,   801,  8196,  8481,
     8449,  4611,   531,   561,   769, 12290,  8226,    19,  4097,     2,
     4369,   274,  4354,  4114, 12291, 16641, 12305,    49, 12321,   260,
     4100,   516,    21, 12546,  8466,  4353,  4371,  4626,   257,    18,
       17,     1,  4386,  8241,   771,  4865,  8705,  8194,  4098, 12561,
      276,    50,   785,  4116,  8209,  4099,   273,  4113,   258,   259,
     4609,    35,  1026,  1025, 16401,   305,    34,   529,   289,   770,
    12289,     4,  4145,  4356, 12306,  8193, 12801,   261, 16386,  4881,
        3,   514,  4129,   545,   306,    36,  4101,    65, 20481,   786,
     4401,  4866,  8721,   291,  8450,  8465,  4115,
};


#define HUFF_VEC2_SIZE    137
#define HUFF_VEC2_MAXBITS  12

static const uint8_t vec2_table[HUFF_VEC2_SIZE][2] = {
    {  19,  5 }, { 165, 10 }, { 211, 11 }, {  46, 11 }, {  75, 10 },
    { 177, 11 }, {  12, 11 }, {  86,  8 }, {  83,  7 }, {  38,  7 },
    { 133,  9 }, { 178, 10 }, {  28, 10 }, { 104,  9 }, {  73,  9 },
    {  35,  5 }, {  52,  6 }, { 113,  9 }, {   8,  9 }, { 101,  8 },
    {  69,  7 }, {   0,  3 }, {  71,  8 }, { 119,  9 }, {  91, 10 },
    { 179, 10 }, { 114,  8 }, { 166, 10 }, {  10, 10 }, {  44, 10 },
    { 145, 10 }, {  66,  6 }, {  21,  6 }, {  24,  8 }, { 146,  9 },
    {  26,  9 }, {  65,  7 }, {   5,  7 }, { 226, 11 }, { 225, 12 },
    {  15, 12 }, { 180, 10 }, { 147,  9 }, { 115,  8 }, {  40,  8 },
    {  89,  9 }, { 134,  9 }, {  84,  7 }, {  54,  7 }, {  42,  9 },
    {  60, 10 }, {  31, 11 }, { 193, 11 }, { 181, 10 }, {  76, 10 },
    { 148,  9 }, {  37,  6 }, {  67,  6 }, {  33,  6 }, {   3,  6 },
    {  17,  6 }, {   2,  6 }, { 102,  8 }, {  87,  8 }, { 116,  8 },
    {  56,  8 }, {  50,  5 }, {  20,  5 }, { 120,  9 }, {  58,  9 },
    {  29, 10 }, { 194, 10 }, { 135,  9 }, {  97,  8 }, {   7,  8 },
    { 105,  9 }, {  13, 11 }, { 241, 12 }, {  16, 12 }, {  45, 10 },
    { 149,  9 }, {  74,  9 }, {  98,  7 }, {  23,  7 }, {  85,  7 },
    {  70,  7 }, { 195, 10 }, { 161, 10 }, { 129,  9 }, {  72,  8 },
    {  51,  5 }, {  36,  5 }, { 117,  8 }, {  61, 10 }, {  11, 10 },
    { 162,  9 }, {   1,  7 }, {   4,  6 }, {  49,  6 }, {  68,  6 },
    {   9,  9 }, {  27,  9 }, { 130,  8 }, {  39,  7 }, {  53,  6 },
    {  99,  7 }, {  25,  8 }, { 150,  9 }, {  90,  9 }, { 103,  8 },
    { 163,  9 }, { 196, 10 }, { 210, 10 }, { 136,  9 }, { 121,  9 },
    {  41,  8 }, { 131,  8 }, {  43,  9 }, { 164,  9 }, { 118,  8 },
    {  88,  8 }, {  81,  7 }, {   6,  7 }, {  55,  7 }, {  59,  9 },
    {  30, 10 }, { 209, 11 }, {  14, 11 }, { 151,  9 }, { 106,  9 },
    {  82,  6 }, {  22,  6 }, { 100,  7 }, { 132,  8 }, {  57,  8 },
    {  18,  4 }, {  34,  4 },
};


#define HUFF_VEC1_SIZE    101
#define HUFF_VEC1_MAXBITS  11
static const uint8_t vec1_table[HUFF_VEC1_SIZE][2] = {
    {   7,  5 }, {  32,  8 }, {  59, 10 }, {  60, 10 }, {  83, 11 },
    {  82, 11 }, {  62, 10 }, {  33,  8 }, {  45,  9 }, {  61, 10 },
    {  84, 11 }, {  85, 11 }, {   1,  6 }, {  13,  5 }, {  19,  6 },
    {  25,  7 }, {  34,  8 }, {  46,  9 }, {  47,  9 }, {  14,  5 },
    {   6,  5 }, {  64, 10 }, {  87, 11 }, {  86, 11 }, {  63, 10 },
    {  88, 11 }, {  90, 11 }, {  35,  8 }, {  26,  7 }, {   0,  7 },
    {  48,  9 }, {  65, 10 }, {  66, 10 }, {  36,  8 }, {  15,  5 },
    {  20,  6 }, {  91, 11 }, {  89, 11 }, {  67, 10 }, {  49,  9 },
    {  50,  9 }, {  69, 10 }, {  92, 11 }, {  93, 11 }, {  27,  7 },
    {   5,  5 }, {  37,  8 }, {  68, 10 }, {  71, 10 }, {  51,  9 },
    {  52,  9 }, {  70, 10 }, {  94, 11 }, {  96, 11 }, {  38,  8 },
    {  21,  6 }, {  16,  5 }, {   4,  5 }, {  28,  7 }, {  53,  9 },
    {  95, 11 }, {  97, 11 }, {  73, 10 }, {  39,  8 }, {  29,  7 },
    {  72, 10 }, {  98, 11 }, {  99, 11 }, {  54,  9 }, {  40,  8 },
    {  22,  6 }, {  30,  7 }, {  55,  9 }, {  74, 10 }, {  76, 10 },
    {  56,  9 }, {  75, 10 }, {  77, 10 }, {  17,  5 }, {   3,  5 },
    {  23,  6 }, {  41,  8 }, {  57,  9 }, {  78, 10 }, {  79, 10 },
    {  31,  7 }, {  10,  4 }, {   9,  4 }, { 100,  5 }, {   2,  5 },
    {  11,  4 }, {   8,  4 }, {  18,  5 }, {  42,  8 }, {  58,  9 },
    {  80, 10 }, {  81, 10 }, {  43,  8 }, {  44,  8 }, {  24,  6 },
    {  12,  4 },
};




static const float default_decorrelation_matrices[] = {
    1.000000,  0.707031, -0.707031,  0.707031,  0.707031,  0.578125,  0.707031,
    0.410156,  0.578125, -0.707031,  0.410156,  0.578125,  0.000000, -0.816406,
    0.500000,  0.652344,  0.500000,  0.269531,  0.500000,  0.269531, -0.500000,
   -0.652344,  0.500000, -0.269531, -0.500000,  0.652344,  0.500000, -0.652344,
    0.500000, -0.269531,  0.445312,  0.601562,  0.511719,  0.371094,  0.195312,
    0.445312,  0.371094, -0.195312, -0.601562, -0.511719,  0.445312,  0.000000,
   -0.632812,  0.000000,  0.632812,  0.445312, -0.371094, -0.195312,  0.601562,
   -0.511719,  0.445312, -0.601562,  0.511719, -0.371094,  0.195312,  0.410156,
    0.558594,  0.500000,  0.410156,  0.289062,  0.148438,  0.410156,  0.410156,
    0.000000, -0.410156, -0.578125, -0.410156,  0.410156,  0.148438, -0.500000,
   -0.410156,  0.289062,  0.558594,  0.410156, -0.148438, -0.500000,  0.410156,
    0.289062, -0.558594,  0.410156, -0.410156,  0.000000,  0.410156, -0.578125,
    0.410156,  0.410156, -0.558594,  0.500000, -0.410156,  0.289062, -0.148438,
};


static const float * const default_decorrelation[] = {
    NULL,
    &default_decorrelation_matrices[0],
    &default_decorrelation_matrices[1],
    &default_decorrelation_matrices[5],
    &default_decorrelation_matrices[14],
    &default_decorrelation_matrices[30],
    &default_decorrelation_matrices[55]
};



static constexpr double kPi = 3.14159265358979323846;

struct BitReaderMSB {
    const uint8_t* data = nullptr;
    int totalBits = 0;
    int pos = 0;
    int windowStart = -64;
    uint64_t window = 0;

    int bitsLeft() const noexcept { return totalBits - pos; }

    uint32_t peekBits(int n) noexcept {
        const int present = std::min(n, bitsLeft());
        if (present <= 0) return 0;
        if (pos < windowStart || pos - windowStart + present > 64) {
            const int firstByte = pos / 8;
            const int bytes = (totalBits + 7) / 8 - firstByte;
            uint64_t raw = 0;
            if (bytes >= 8) {
                std::memcpy(&raw, data + firstByte, sizeof(raw));
            } else {
                std::memcpy(&raw, data + firstByte, bytes);
            }
            window = _byteswap_uint64(raw);
            windowStart = firstByte * 8;
        }
        // Packet ends can fall inside the last byte. Preserve zero fill past that bit.
        const uint64_t leftAligned = window << (pos - windowStart);
        return static_cast<uint32_t>(leftAligned >> (64 - present)) << (n - present);
    }

    uint32_t getBits(int n) noexcept {
        uint32_t v = peekBits(n);
        pos += n;
        return v;
    }

    int32_t getSBits(int n) noexcept {
        uint32_t v = getBits(n);
        if (n > 0 && (v & (1u << (n - 1)))) {
            v |= (~0u << n);
        }
        return static_cast<int32_t>(v);
    }

    uint32_t getBit1() noexcept { return getBits(1); }
    void skipBits(int n) noexcept { pos += n; }
};

struct HuffNode {
    int32_t child[2] = {-1, -1};
    int32_t sym = 0;
    bool isLeaf = false;
};

struct HuffTable {
    static constexpr int kPrefixBits = 9;

    struct PrefixEntry {
        int16_t node;
        uint8_t consumedBits;
    };

    std::vector<HuffNode> nodes;
    std::array<PrefixEntry, 1 << kPrefixBits> prefixes{};

    void initFromLengths(const uint8_t* lens, int lenStride, const void* syms, int symSize, int symStride, int count, int symOffset) {
        nodes.clear();
        nodes.push_back(HuffNode{});
        const uint8_t* sp = static_cast<const uint8_t*>(syms);
        uint64_t code = 0;
        for (int i = 0; i < count; ++i) {
            int len = lens[i * lenStride];
            if (len <= 0 || len > 32) continue;
            int32_t sym = 0;
            if (symSize == 1) sym = sp[i * symStride];
            else if (symSize == 2) { uint16_t s16 = 0; std::memcpy(&s16, sp + i * symStride, 2); sym = s16; }
            sym += symOffset;
            int cur = 0;
            for (int b = 31; b >= 32 - len; --b) {
                int bit = static_cast<int>((code >> b) & 1ULL);
                if (nodes[cur].child[bit] < 0) {
                    int next = static_cast<int>(nodes.size());
                    nodes[cur].child[bit] = next;
                    nodes.push_back(HuffNode{});
                }
                cur = nodes[cur].child[bit];
            }
            nodes[cur].isLeaf = true;
            nodes[cur].sym = sym;
            code += (1ULL << (32 - len));
        }

        // Short codes finish at a leaf. Long codes resume at the node following the prefix.
        for (int prefix = 0; prefix < static_cast<int>(prefixes.size()); ++prefix) {
            int cur = 0;
            int consumed = 0;
            while (consumed < kPrefixBits && cur >= 0 && !nodes[cur].isLeaf) {
                const int bit = (prefix >> (kPrefixBits - 1 - consumed)) & 1;
                cur = nodes[cur].child[bit];
                ++consumed;
            }
            prefixes[prefix] = {static_cast<int16_t>(cur), static_cast<uint8_t>(consumed)};
        }
    }

    int32_t decode(BitReaderMSB& br) const noexcept {
        int cur = 0;
        const PrefixEntry first = prefixes[br.peekBits(kPrefixBits)];
        if (br.bitsLeft() >= first.consumedBits) {
            br.skipBits(first.consumedBits);
            cur = first.node;
            if (cur < 0) return -999999;
        }
        while (!nodes[cur].isLeaf) {
            if (br.bitsLeft() <= 0) return -999999;
            int bit = static_cast<int>(br.getBit1());
            cur = nodes[cur].child[bit];
            if (cur < 0) return -999999;
        }
        return nodes[cur].sym;
    }
};

static void ConvertPcm16(const float* input, size_t count, int16_t* output) noexcept {
    const __m128 scale = _mm_set1_ps(32768.0f);
    const __m128 low = _mm_set1_ps(-32768.0f);
    const __m128 high = _mm_set1_ps(32767.0f);
    const auto convert4 = [&](const float* samples) {
        const __m128 scaled = _mm_mul_ps(_mm_loadu_ps(samples), scale);
        const __m128 clamped = _mm_min_ps(high, _mm_max_ps(low, scaled));
        return _mm_cvtps_epi32(_mm_and_ps(clamped, _mm_cmpord_ps(clamped, clamped)));
    };
    size_t i = 0;
    for (; count - i >= 8; i += 8) {
        const __m128i packed = _mm_packs_epi32(convert4(input + i), convert4(input + i + 4));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(output + i), packed);
    }
    for (; i < count; ++i) {
        const float value = std::clamp(input[i] * 32768.0f, -32768.0f, 32767.0f);
        output[i] = std::isnan(value) ? 0 : static_cast<int16_t>(std::lrintf(value));
    }
}

struct XmaStaticTables {
    HuffTable sfVlc;
    HuffTable sfRlVlc;
    HuffTable coefVlc[2];
    HuffTable vec4Vlc;
    HuffTable vec2Vlc;
    HuffTable vec1Vlc;
    float sineWin[3][512]{}; // 0: 128, 1: 256, 2: 512
    // Precomputed O(N log N) DCT-IV via M = N/2 complex FFT tables for N in {128, 256, 512} (M in {64, 128, 256}).
    uint16_t imdctBitRev[3][256]{};
    float imdctFftTwRe[3][256]{};
    float imdctFftTwIm[3][256]{};
    float imdctRotCos[3][256]{};
    float imdctRotSin[3][256]{};
    static constexpr int kPow10MinExp = -256;
    static constexpr int kPow10MaxExp = 255;
    float pow10Table[512]{};

    XmaStaticTables() {
        sfVlc.initFromLengths(&scale_table[0][1], 2, &scale_table[0][0], 1, 2, HUFF_SCALE_SIZE, -60);
        sfRlVlc.initFromLengths(&scale_rl_table[0][1], 2, &scale_rl_table[0][0], 1, 2, HUFF_SCALE_RL_SIZE, 0);
        coefVlc[0].initFromLengths(coef0_lens, 1, coef0_syms, 2, 2, HUFF_COEF0_SIZE, 0);
        coefVlc[1].initFromLengths(&coef1_table[0][1], 2, &coef1_table[0][0], 1, 2, HUFF_COEF1_SIZE, 0);
        vec4Vlc.initFromLengths(vec4_lens, 1, vec4_syms, 2, 2, HUFF_VEC4_SIZE, -1);
        vec2Vlc.initFromLengths(&vec2_table[0][1], 2, &vec2_table[0][0], 1, 2, HUFF_VEC2_SIZE, -1);
        vec1Vlc.initFromLengths(&vec1_table[0][1], 2, &vec1_table[0][0], 1, 2, HUFF_VEC1_SIZE, 0);

        for (int b = 0; b < 3; ++b) {
            int n = 128 << b;
            for (int i = 0; i < n; ++i) {
                sineWin[b][i] = static_cast<float>(std::sin((i + 0.5) * kPi / (2.0 * n)));
            }
            const int m = n >> 1;
            imdctBitRev[b][0] = 0u;
            int j = 0;
            for (int i = 1; i < m; ++i) {
                int bit = m >> 1;
                while ((j & bit) != 0) {
                    j ^= bit;
                    bit >>= 1;
                }
                j ^= bit;
                imdctBitRev[b][i] = static_cast<uint16_t>(j);
            }
            for (int len = 2; len <= m; len <<= 1) {
                const int halfLen = len >> 1;
                const int off = halfLen - 1;
                const double step = -2.0 * kPi / static_cast<double>(len);
                for (int k = 0; k < halfLen; ++k) {
                    const double ang = step * static_cast<double>(k);
                    imdctFftTwRe[b][off + k] = static_cast<float>(std::cos(ang));
                    imdctFftTwIm[b][off + k] = static_cast<float>(std::sin(ang));
                }
            }
            for (int k = 0; k < m; ++k) {
                const double phi = (kPi / static_cast<double>(n)) * (static_cast<double>(k) + 0.125);
                imdctRotCos[b][k] = static_cast<float>(std::cos(phi));
                imdctRotSin[b][k] = static_cast<float>(std::sin(phi));
            }
        }

        for (int exp = kPow10MinExp; exp <= kPow10MaxExp; ++exp) {
            pow10Table[exp - kPow10MinExp] = std::pow(10.0f, static_cast<float>(exp) / 20.0f);
        }
    }
};

static const XmaStaticTables& getTables() {
    static const XmaStaticTables t;
    return t;
}

static inline int ilog2(int v) noexcept {
    int r = 0;
    while (v >>= 1) ++r;
    return r;
}

static uint32_t getLargeVal(BitReaderMSB& br) noexcept {
    int nBits = 8;
    if (br.getBit1()) {
        nBits += 8;
        if (br.getBit1()) {
            nBits += 8;
            if (br.getBit1()) nBits += 7;
        }
    }
    return br.getBits(nBits);
}

static void imdctHalfFast(const XmaStaticTables& tbl, float* dst, const float* src, int N, float scale) noexcept {
    const int b = ilog2(N) - 7; // 128->0, 256->1, 512->2
    const int m = N >> 1;       // 64, 128, 256
    const uint16_t* const bitRev = tbl.imdctBitRev[b];
    const float* const twRe = tbl.imdctFftTwRe[b];
    const float* const twIm = tbl.imdctFftTwIm[b];
    const float* const rotC = tbl.imdctRotCos[b];
    const float* const rotS = tbl.imdctRotSin[b];

    alignas(16) float re[256];
    alignas(16) float im[256];

    // 1. Pre-rotation directly into bit-reversed order:
    //    u[k] = (src[2k] + i * src[N - 1 - 2k]) * (cos(phi_k) - i * sin(phi_k))
    for (int k = 0; k < m; ++k) {
        const float xr = src[k << 1];
        const float xi = src[N - 1 - (k << 1)];
        const float c = rotC[k];
        const float s = rotS[k];
        const int rev = bitRev[k];
        re[rev] = xr * c + xi * s;
        im[rev] = xi * c - xr * s;
    }

    // 2. Fused Radix-4 first two FFT stages (len=2 & len=4)
    for (int i = 0; i < m; i += 4) {
        const float r0 = re[i + 0], i0 = im[i + 0];
        const float r1 = re[i + 1], i1 = im[i + 1];
        const float r2 = re[i + 2], i2 = im[i + 2];
        const float r3 = re[i + 3], i3 = im[i + 3];

        const float a0r = r0 + r1, a0i = i0 + i1;
        const float a1r = r0 - r1, a1i = i0 - i1;
        const float a2r = r2 + r3, a2i = i2 + i3;
        const float a3r = r2 - r3, a3i = i2 - i3;

        re[i + 0] = a0r + a2r; im[i + 0] = a0i + a2i;
        re[i + 2] = a0r - a2r; im[i + 2] = a0i - a2i;
        re[i + 1] = a1r + a3i; im[i + 1] = a1i - a3r;
        re[i + 3] = a1r - a3i; im[i + 3] = a1i + a3r;
    }

    // 3. Remaining Radix-2 SSE2 FFT stages (len = 8 .. m)
    for (int len = 8; len <= m; len <<= 1) {
        const int halfLen = len >> 1;
        const float* const stageRe = twRe + (halfLen - 1);
        const float* const stageIm = twIm + (halfLen - 1);
        for (int i = 0; i < m; i += len) {
            float* const rU = re + i;
            float* const iU = im + i;
            float* const rV = rU + halfLen;
            float* const iV = iU + halfLen;
            for (int k = 0; k < halfLen; k += 4) {
                const __m128 wRe = _mm_loadu_ps(stageRe + k);
                const __m128 wIm = _mm_loadu_ps(stageIm + k);
                const __m128 uRe = _mm_loadu_ps(rU + k);
                const __m128 uIm = _mm_loadu_ps(iU + k);
                const __m128 xRe = _mm_loadu_ps(rV + k);
                const __m128 xIm = _mm_loadu_ps(iV + k);
                const __m128 vRe = _mm_sub_ps(_mm_mul_ps(xRe, wRe), _mm_mul_ps(xIm, wIm));
                const __m128 vIm = _mm_add_ps(_mm_mul_ps(xRe, wIm), _mm_mul_ps(xIm, wRe));
                _mm_storeu_ps(rU + k, _mm_add_ps(uRe, vRe));
                _mm_storeu_ps(iU + k, _mm_add_ps(uIm, vIm));
                _mm_storeu_ps(rV + k, _mm_sub_ps(uRe, vRe));
                _mm_storeu_ps(iV + k, _mm_sub_ps(uIm, vIm));
            }
        }
    }

    // 4. Post-rotation & reversed scatter:
    //    W[r] = U[r] * (cos(phi_r) - i * sin(phi_r))
    //    dst[N - 1 - 2r] =  scale * Re(W[r])
    //    dst[2r]         = -scale * Im(W[r])
    for (int r = 0; r < m; ++r) {
        const float ur = re[r];
        const float ui = im[r];
        const float c = rotC[r];
        const float s = rotS[r];
        const float wr = ur * c + ui * s;
        const float wi = ui * c - ur * s;
        dst[N - 1 - (r << 1)] = wr * scale;
        dst[r << 1]           = -wi * scale;
    }
}

static inline float lookupPow10(const XmaStaticTables& tbl, int exp) noexcept {
    if (exp >= XmaStaticTables::kPow10MinExp && exp <= XmaStaticTables::kPow10MaxExp) {
        return tbl.pow10Table[exp - XmaStaticTables::kPow10MinExp];
    }
    return std::pow(10.0f, static_cast<float>(exp) / 20.0f);
}

struct Xma2StreamState {
    static constexpr int kSamplesPerFrame = 512;
    static constexpr int kMaxSubframes = 4;
    static constexpr int kMinSubframe = 128;
    static constexpr int kNumBlockSizes = 3; // 512, 256, 128
    static constexpr int kMaxBands = 29;

    struct ChanState {
        int prevBlockLen = kSamplesPerFrame;
        int numSubframes = 0;
        int curSubframe = 0;
        int decodedSamples = 0;
        int subframeLen[kMaxSubframes]{};
        int subframeOff[kMaxSubframes]{};
        int reuseSf = 0;
        int sfIdx = 0;
        int tableIdx = 0;
        int sfStep = 1;
        int maxSf = 0;
        int savedSf[2][kMaxBands]{};
        int* sf = nullptr;
        int quantStep = 0;
        int numVecCoeffs = 0;
        int transmitCoefs = 0;
        int grouped = 0;
        float out[kSamplesPerFrame * 2]{};
        float* coeffs = nullptr;
    };

    int sampleRate = 32000;
    int channels = 1;
    int numSfb[kNumBlockSizes]{};
    int16_t sfbOffsets[kNumBlockSizes][kMaxBands + 1]{};
    int8_t sfOffsets[kNumBlockSizes][kNumBlockSizes][kMaxBands]{};

    ChanState ch[2]{};
    bool skipFrame = true;
    uint32_t initialSkipSamplesRemaining = 64u;
    std::vector<uint8_t> bitBuf;
    int bitBufBits = 0;
    std::vector<float> tmp;
    std::vector<float> floatOut;

    void init(int inSampleRate, int inChannels) {
        sampleRate = inSampleRate;
        channels = inChannels;
        const int effRate = (sampleRate > 44100) ? 48000 : (sampleRate > 32000 ? 44100 : (sampleRate > 24000 ? 32000 : 24000));

        std::memset(numSfb, 0, sizeof(numSfb));
        std::memset(sfbOffsets, 0, sizeof(sfbOffsets));
        std::memset(sfOffsets, 0, sizeof(sfOffsets));

        for (int i = 0; i < kNumBlockSizes; ++i) {
            int sfLen = kSamplesPerFrame >> i;
            int band = 1;
            sfbOffsets[i][0] = 0;
            for (int x = 0; x < kMaxBands - 1 && sfbOffsets[i][band - 1] < sfLen; ++x) {
                int off = (sfLen * 2 * critical_freq[x]) / effRate + 2;
                off &= ~3;
                if (off > sfbOffsets[i][band - 1]) sfbOffsets[i][band++] = static_cast<int16_t>(off);
                if (off >= sfLen) break;
            }
            sfbOffsets[i][band - 1] = static_cast<int16_t>(sfLen);
            numSfb[i] = band - 1;
        }
        for (int i = 0; i < kNumBlockSizes; ++i) {
            for (int b = 0; b < numSfb[i]; ++b) {
                int off = ((sfbOffsets[i][b] + sfbOffsets[i][b + 1] - 1) << i) >> 1;
                for (int x = 0; x < kNumBlockSizes; ++x) {
                    int v = 0;
                    while (v + 1 < numSfb[x] && (sfbOffsets[x][v + 1] << x) < off) ++v;
                    sfOffsets[i][x][b] = static_cast<int8_t>(v);
                }
            }
        }
        tmp.assign(kSamplesPerFrame, 0.0f);
        reset();
    }

    void reset() {
        ch[0] = ChanState{};
        ch[1] = ChanState{};
        skipFrame = true;
        initialSkipSamplesRemaining = 64u;
        bitBuf.clear();
        bitBufBits = 0;
        floatOut.clear();
    }

    void appendBits(const uint8_t* src, int startBit, int nBits) {
        if (nBits <= 0) return;
        const int endBit = startBit + nBits;
        bitBuf.resize((bitBufBits + nBits + 7) / 8);
        BitReaderMSB reader{src, endBit, startBit};
        int dstByte = bitBufBits / 8;
        if (const int dstOffset = bitBufBits % 8; dstOffset != 0) {
            const int copied = std::min(8 - dstOffset, nBits);
            bitBuf[dstByte++] |= static_cast<uint8_t>(reader.getBits(copied) << (8 - dstOffset - copied));
        }
        const int wholeBytes = reader.bitsLeft() / 8;
        const uint8_t* source = src + reader.pos / 8;
        if (const int srcOffset = reader.pos % 8; srcOffset == 0) {
            std::memcpy(bitBuf.data() + dstByte, source, wholeBytes);
        } else {
            for (int i = 0; i < wholeBytes; ++i) {
                bitBuf[dstByte + i] = static_cast<uint8_t>((source[i] << srcOffset) | (source[i + 1] >> (8 - srcOffset)));
            }
        }
        reader.skipBits(wholeBytes * 8);
        if (const int tail = reader.bitsLeft(); tail != 0) {
            bitBuf[dstByte + wholeBytes] = static_cast<uint8_t>(reader.getBits(tail) << (8 - tail));
        }
        bitBufBits += nBits;
    }

    bool decodeOneFrame(const XmaStaticTables& tbl, BitReaderMSB& br, int frameLenBits) {
        const int frameStart = br.pos;
        for (int c = 0; c < channels; ++c) ch[c].numSubframes = 0;
        uint16_t numSamp[2]{};
        uint8_t hasSf[2]{};
        int chForCur = channels;
        int fixedLayout = (br.getBit1() != 0) ? 1 : 0;
        int minChLen = 0;
        while (minChLen < kSamplesPerFrame) {
            for (int c = 0; c < channels; ++c) {
                if (numSamp[c] == minChLen) {
                    if (fixedLayout || chForCur == 1 || minChLen == kSamplesPerFrame - kMinSubframe)
                        hasSf[c] = 1;
                    else
                        hasSf[c] = static_cast<uint8_t>(br.getBit1());
                } else {
                    hasSf[c] = 0;
                }
            }
            int sfLen = 0;
            if (minChLen == kSamplesPerFrame - kMinSubframe) {
                sfLen = kMinSubframe;
            } else {
                int shift = 0;
                if (br.getBit1()) shift = 1 + static_cast<int>(br.getBits(1));
                sfLen = kSamplesPerFrame >> shift;
            }
            if (sfLen < kMinSubframe || sfLen > kSamplesPerFrame) return false;
            minChLen += sfLen;
            for (int c = 0; c < channels; ++c) {
                if (hasSf[c]) {
                    if (ch[c].numSubframes >= kMaxSubframes) return false;
                    ch[c].subframeLen[ch[c].numSubframes++] = sfLen;
                    numSamp[c] = static_cast<uint16_t>(numSamp[c] + sfLen);
                    if (numSamp[c] > kSamplesPerFrame) return false;
                } else if (numSamp[c] <= minChLen) {
                    if (numSamp[c] < minChLen) { chForCur = 0; minChLen = numSamp[c]; }
                    ++chForCur;
                }
            }
        }
        for (int c = 0; c < channels; ++c) {
            int off = 0;
            for (int i = 0; i < ch[c].numSubframes; ++i) {
                ch[c].subframeOff[i] = off;
                off += ch[c].subframeLen[i];
            }
        }

        if (channels > 1 && br.getBit1()) {
            if (br.getBit1()) br.skipBits(channels * channels * 4);
        }
        br.skipBits(8); // drc_gain
        if (br.getBit1()) {
            if (br.getBit1()) br.skipBits(10);
            if (br.getBit1()) br.skipBits(10);
        }

        for (int c = 0; c < channels; ++c) {
            ch[c].decodedSamples = 0;
            ch[c].curSubframe = 0;
            ch[c].reuseSf = 0;
        }

        bool parsedAll = false;
        while (!parsedAll) {
            int off = kSamplesPerFrame;
            int sfLen = kSamplesPerFrame;
            int totalRem = kSamplesPerFrame * channels;
            for (int c = 0; c < channels; ++c) {
                ch[c].grouped = 0;
                if (off > ch[c].decodedSamples) {
                    off = ch[c].decodedSamples;
                    sfLen = ch[c].subframeLen[ch[c].curSubframe];
                }
            }
            int chList[2]{};
            int nChCur = 0;
            for (int c = 0; c < channels; ++c) {
                totalRem -= ch[c].decodedSamples;
                if (off == ch[c].decodedSamples && sfLen == ch[c].subframeLen[ch[c].curSubframe]) {
                    totalRem -= sfLen;
                    ch[c].decodedSamples += sfLen;
                    chList[nChCur++] = c;
                }
            }
            if (totalRem == 0) parsedAll = true;

            int tblIdx = ilog2(kSamplesPerFrame / sfLen);
            int nBands = numSfb[tblIdx];
            const int16_t* curSfb = sfbOffsets[tblIdx];
            int outOff = off + (kSamplesPerFrame >> 1);
            for (int i = 0; i < nChCur; ++i) ch[chList[i]].coeffs = &ch[chList[i]].out[outOff];
            int escLen = ilog2(sfLen - 1) + 1;

            if (br.getBit1()) {
                int fill = static_cast<int>(br.getBits(2));
                if (!fill) {
                    int l = static_cast<int>(br.getBits(4));
                    fill = static_cast<int>(br.getBits(l)) + 1;
                }
                br.skipBits(fill);
            }
            if (br.getBit1()) return false;

            bool hasStereoXform = false;
            uint8_t xformBand[kMaxBands]{};
            if (channels > 1) {
                if (br.getBit1()) return false;
                if (nChCur == 2) {
                    if (br.getBit1()) {
                        if (br.getBit1()) return false;
                    } else {
                        hasStereoXform = true;
                    }
                    if (hasStereoXform) {
                        if (!br.getBit1()) {
                            for (int b = 0; b < nBands; ++b) xformBand[b] = static_cast<uint8_t>(br.getBit1());
                        } else {
                            std::memset(xformBand, 1, nBands);
                        }
                    }
                }
            }

            int anyCoefs = 0;
            for (int i = 0; i < nChCur; ++i) {
                int c = chList[i];
                ch[c].transmitCoefs = static_cast<int>(br.getBit1());
                if (ch[c].transmitCoefs) anyCoefs = 1;
            }

            int transmitNumVec = 0;
            if (anyCoefs) {
                int qStep = 90;
                transmitNumVec = static_cast<int>(br.getBit1());
                if (transmitNumVec) {
                    int nBits = ilog2((sfLen + 3) / 4) + 1;
                    for (int i = 0; i < nChCur; ++i) {
                        int c = chList[i];
                        int nvc = static_cast<int>(br.getBits(nBits)) << 2;
                        if (nvc > sfLen) return false;
                        ch[c].numVecCoeffs = nvc;
                    }
                } else {
                    for (int i = 0; i < nChCur; ++i) ch[chList[i]].numVecCoeffs = sfLen;
                }
                int step = br.getSBits(6);
                qStep += step;
                if (step == -32 || step == 31) {
                    int sign = (step == 31) ? 0 : -1;
                    int q = 0;
                    int s5 = 0;
                    while (br.bitsLeft() > 5 && (s5 = static_cast<int>(br.getBits(5))) == 31) q += 31;
                    qStep += ((q + s5) ^ sign) - sign;
                }
                if (nChCur == 1) {
                    ch[chList[0]].quantStep = qStep;
                } else {
                    int modLen = static_cast<int>(br.getBits(3));
                    for (int i = 0; i < nChCur; ++i) {
                        int c = chList[i];
                        ch[c].quantStep = qStep;
                        if (br.getBit1()) {
                            ch[c].quantStep += modLen ? (static_cast<int>(br.getBits(modLen)) + 1) : 1;
                        }
                    }
                }

                for (int i = 0; i < nChCur; ++i) {
                    int c = chList[i];
                    ch[c].sf = ch[c].savedSf[!ch[c].sfIdx];
                    if (ch[c].reuseSf) {
                        const int8_t* sfo = sfOffsets[tblIdx][ch[c].tableIdx];
                        for (int b = 0; b < nBands; ++b)
                            ch[c].sf[b] = ch[c].savedSf[ch[c].sfIdx][sfo[b]];
                    }
                    if (!ch[c].curSubframe || br.getBit1()) {
                        if (!ch[c].reuseSf) {
                            ch[c].sfStep = static_cast<int>(br.getBits(2)) + 1;
                            int val = 45 / ch[c].sfStep;
                            for (int b = 0; b < nBands; ++b) {
                                int d = tbl.sfVlc.decode(br);
                                if (d < -1000) return false;
                                val += d;
                                ch[c].sf[b] = val;
                            }
                        } else {
                            for (int b = 0; b < nBands; ++b) {
                                int idx = tbl.sfRlVlc.decode(br);
                                if (idx < 0) return false;
                                int skip = 0, val = 0, sign = 0;
                                if (idx == 0) {
                                    uint32_t code = br.getBits(14);
                                    val = static_cast<int>(code >> 6);
                                    sign = static_cast<int>(code & 1) - 1;
                                    skip = static_cast<int>((code & 0x3f) >> 1);
                                } else if (idx == 1) {
                                    break;
                                } else {
                                    skip = scale_rl_run[idx];
                                    val = scale_rl_level[idx];
                                    sign = static_cast<int>(br.getBit1()) - 1;
                                }
                                b += skip;
                                if (b >= nBands) return false;
                                ch[c].sf[b] += (val ^ sign) - sign;
                            }
                        }
                        ch[c].sfIdx = !ch[c].sfIdx;
                        ch[c].tableIdx = tblIdx;
                        ch[c].reuseSf = 1;
                    }
                    ch[c].maxSf = ch[c].sf[0];
                    for (int b = 1; b < nBands; ++b) ch[c].maxSf = std::max(ch[c].maxSf, ch[c].sf[b]);
                }
            }

            for (int i = 0; i < nChCur; ++i) {
                int c = chList[i];
                if (ch[c].transmitCoefs && br.pos < frameStart + frameLenBits) {
                    int vt = static_cast<int>(br.getBit1());
                    const HuffTable& cvlc = tbl.coefVlc[vt];
                    const uint16_t* runT = vt ? coef1_run : coef0_run;
                    const float* lvlT = vt ? coef1_level : coef0_level;
                    int rlMode = 0, curC = 0, nZeros = 0;
                    while ((transmitNumVec || !rlMode) && (curC + 3 < ch[c].numVecCoeffs)) {
                        float vals[4]{};
                        int32_t idx = tbl.vec4Vlc.decode(br);
                        if (idx < -1000) return false;
                        if (idx < 0) {
                            for (int k = 0; k < 4; k += 2) {
                                int32_t idx2 = tbl.vec2Vlc.decode(br);
                                if (idx2 < -1000) return false;
                                if (idx2 < 0) {
                                    uint32_t v0 = static_cast<uint32_t>(tbl.vec1Vlc.decode(br));
                                    if (v0 == HUFF_VEC1_SIZE - 1) v0 += getLargeVal(br);
                                    uint32_t v1 = static_cast<uint32_t>(tbl.vec1Vlc.decode(br));
                                    if (v1 == HUFF_VEC1_SIZE - 1) v1 += getLargeVal(br);
                                    vals[k] = static_cast<float>(v0);
                                    vals[k + 1] = static_cast<float>(v1);
                                } else {
                                    vals[k] = static_cast<float>(idx2 >> 4);
                                    vals[k + 1] = static_cast<float>(idx2 & 0xF);
                                }
                            }
                        } else {
                            vals[0] = static_cast<float>((idx >> 12) & 0xF);
                            vals[1] = static_cast<float>((idx >> 8) & 0xF);
                            vals[2] = static_cast<float>((idx >> 4) & 0xF);
                            vals[3] = static_cast<float>(idx & 0xF);
                        }
                        for (int k = 0; k < 4; ++k) {
                            if (vals[k] != 0.0f) {
                                int sign = static_cast<int>(br.getBit1()) - 1;
                                ch[c].coeffs[curC] = sign ? -vals[k] : vals[k];
                                nZeros = 0;
                            } else {
                                ch[c].coeffs[curC] = 0.0f;
                                if (++nZeros > (sfLen >> 8)) rlMode = 1;
                            }
                            ++curC;
                        }
                    }
                    if (curC < sfLen) {
                        std::memset(&ch[c].coeffs[curC], 0, sizeof(float) * (sfLen - curC));
                        int mask = sfLen - 1;
                        for (int offC = curC; offC < sfLen; ++offC) {
                            int32_t code = cvlc.decode(br);
                            if (code < 0) return false;
                            if (code > 1) {
                                offC += runT[code];
                                int sign = static_cast<int>(br.getBit1()) - 1;
                                ch[c].coeffs[offC & mask] = sign ? -lvlT[code] : lvlT[code];
                            } else if (code == 1) {
                                break;
                            } else {
                                uint32_t lv = getLargeVal(br);
                                if (br.getBit1()) {
                                    if (br.getBit1()) {
                                        if (br.getBit1()) return false;
                                        offC += static_cast<int>(br.getBits(escLen)) + 4;
                                    } else {
                                        offC += static_cast<int>(br.getBits(2)) + 1;
                                    }
                                }
                                int sign = static_cast<int>(br.getBit1()) - 1;
                                ch[c].coeffs[offC & mask] = sign ? -static_cast<float>(lv) : static_cast<float>(lv);
                            }
                        }
                    }
                } else {
                    std::memset(ch[c].coeffs, 0, sizeof(float) * sfLen);
                }
            }

            if (anyCoefs) {
                if (hasStereoXform && nChCur == 2) {
                    for (int b = 0; b < nBands; ++b) {
                        int s0 = curSfb[b], s1 = std::min<int>(curSfb[b + 1], sfLen);
                        if (xformBand[b]) {
                            for (int y = s0; y < s1; ++y) {
                                float a = ch[0].coeffs[y], d = ch[1].coeffs[y];
                                ch[0].coeffs[y] = a - d;
                                ch[1].coeffs[y] = a + d;
                            }
                        } else {
                            constexpr float kScale = 181.0f / 128.0f;
                            for (int y = s0; y < s1; ++y) {
                                ch[0].coeffs[y] *= kScale;
                                ch[1].coeffs[y] *= kScale;
                            }
                        }
                    }
                }

                float imdctScale = 1.0f / static_cast<float>(sfLen >> 1) / 32768.0f;
                for (int i = 0; i < nChCur; ++i) {
                    int c = chList[i];
                    for (int b = 0; b < nBands; ++b) {
                        int s0 = curSfb[b], s1 = std::min<int>(curSfb[b + 1], sfLen);
                        int exp = ch[c].quantStep - (ch[c].maxSf - ch[c].sf[b]) * ch[c].sfStep;
                        float quant = lookupPow10(tbl, exp);
                        for (int y = s0; y < s1; ++y) tmp[y] = ch[c].coeffs[y] * quant;
                    }
                    imdctHalfFast(tbl, ch[c].coeffs, tmp.data(), sfLen, imdctScale);
                }
            }

            for (int i = 0; i < nChCur; ++i) {
                int c = chList[i];
                int winlen = ch[c].prevBlockLen;
                float* start = ch[c].coeffs - (winlen >> 1);
                if (sfLen < winlen) {
                    start += (winlen - sfLen) >> 1;
                    winlen = sfLen;
                }
                int wIdx = ilog2(winlen) - 7;
                const float* win = tbl.sineWin[wIdx];
                int half = winlen >> 1;
                for (int k = 0; k < half; ++k) {
                    int idx0 = k;
                    int idx1 = 2 * half - 1 - k;
                    float s0 = start[idx0];
                    float s1 = start[idx1];
                    float wi = win[idx0];
                    float wj = win[idx1];
                    start[idx0] = s0 * wj - s1 * wi;
                    start[idx1] = s0 * wi + s1 * wj;
                }
                ch[c].prevBlockLen = sfLen;
                ++ch[c].curSubframe;
            }
        }

        if (!skipFrame) {
            size_t base = floatOut.size();
            floatOut.resize(base + kSamplesPerFrame * channels);
            for (int s = 0; s < kSamplesPerFrame; ++s) {
                for (int c = 0; c < channels; ++c) {
                    floatOut[base + s * channels + c] = ch[c].out[s];
                }
            }
        } else {
            skipFrame = false;
        }
        for (int c = 0; c < channels; ++c) {
            std::memmove(&ch[c].out[0], &ch[c].out[kSamplesPerFrame], sizeof(float) * (kSamplesPerFrame >> 1));
        }

        br.pos = frameStart + frameLenBits;
        return true;
    }

    bool decodePackets(const uint8_t* data, size_t numPackets, std::vector<int16_t>& outPcm) {
        outPcm.clear();
        if (!data || numPackets == 0 || channels < 1 || channels > 2) return false;
        const auto& tbl = getTables();
        floatOut.clear();
        bool anyValidHeader = false;

        for (size_t p = 0; p < numPackets; ++p) {
            const uint8_t* pkt = data + p * 2048;
            uint32_t hdr = (uint32_t(pkt[0]) << 24) | (uint32_t(pkt[1]) << 16) | (uint32_t(pkt[2]) << 8) | uint32_t(pkt[3]);
            int frameCount = static_cast<int>((hdr >> 26) & 0x3Fu);
            int firstOff = static_cast<int>((hdr >> 11) & 0x7FFFu);
            constexpr int kPayloadBits = 2044 * 8;
            if (firstOff >= kPayloadBits) {
                // Continuation packet (e.g. firstOff == 0x7FFF, frameCount == 0): entire payload
                // belongs to the spanning frame currently buffered in bitBuf.
                anyValidHeader = true;
                if (bitBufBits > 0) {
                    appendBits(pkt + 4, 0, kPayloadBits);
                    if (bitBufBits >= 15) {
                        BitReaderMSB brSpan{ bitBuf.data(), bitBufBits, 0 };
                        const int flen = static_cast<int>(brSpan.getBits(15));
                        if (flen > 15 && flen != 0x7FFF && flen <= bitBufBits) {
                            decodeOneFrame(tbl, brSpan, flen - 15);
                            bitBuf.clear();
                            bitBufBits = 0;
                        } else if (flen == 0 || flen == 0x7FFF) {
                            bitBuf.clear();
                            bitBufBits = 0;
                        }
                    }
                }
                continue;
            }
            anyValidHeader = true;

            if (bitBufBits > 0 && firstOff > 0) {
                appendBits(pkt + 4, 0, firstOff);
                BitReaderMSB br{ bitBuf.data(), bitBufBits, 0 };
                if (br.bitsLeft() >= 15) {
                    int flen = static_cast<int>(br.getBits(15));
                    if (flen > 15 && flen != 0x7FFF && flen <= bitBufBits) {
                        decodeOneFrame(tbl, br, flen - 15);
                    }
                }
                bitBuf.clear();
                bitBufBits = 0;
            } else if (bitBufBits > 0 && firstOff == 0) {
                bitBuf.clear();
                bitBufBits = 0;
            }

            BitReaderMSB br{ pkt + 4, kPayloadBits, firstOff };
            for (int fi = 0; fi < frameCount || br.bitsLeft() >= 15; ++fi) {
                if (br.bitsLeft() < 15) break;
                int fStart = br.pos;
                int flen = static_cast<int>(br.getBits(15));
                if (flen == 0 || flen == 0x7FFF) break;
                if (fStart + flen <= kPayloadBits) {
                    if (!decodeOneFrame(tbl, br, flen - 15)) break;
                    int more = (pkt[4 + ((fStart + flen - 1) >> 3)] >> (7 - ((fStart + flen - 1) & 7))) & 1;
                    br.pos = fStart + flen;
                    if (!more) break;
                } else {
                    bitBuf.clear();
                    bitBufBits = 0;
                    appendBits(pkt + 4, fStart, kPayloadBits - fStart);
                    break;
                }
            }
        }

        if (!anyValidHeader) {
            return false;
        }

        const size_t wantSkipSamp = static_cast<size_t>(initialSkipSamplesRemaining) * static_cast<size_t>(channels);
        const size_t skipSamp = std::min<size_t>(wantSkipSamp, floatOut.size());
        initialSkipSamplesRemaining -= static_cast<uint32_t>(skipSamp / static_cast<size_t>(channels));

        const size_t avail = floatOut.size() - skipSamp;
        outPcm.resize(avail);
        if (avail != 0u) ConvertPcm16(floatOut.data() + skipSamp, avail, outPcm.data());
        return true;
    }

    static inline uint32_t readPacketHeader(const uint8_t* pkt, int& outFrameCount, int& outFirstOff, uint32_t& outSkipPackets) noexcept {
        const uint32_t hdr = (uint32_t(pkt[0]) << 24) | (uint32_t(pkt[1]) << 16) |
                             (uint32_t(pkt[2]) << 8)  | uint32_t(pkt[3]);
        outFrameCount  = static_cast<int>((hdr >> 26) & 0x3Fu);
        outFirstOff    = static_cast<int>((hdr >> 11) & 0x7FFFu);
        outSkipPackets = static_cast<uint32_t>(pkt[3]);
        return hdr;
    }

    bool decodeHardwareBuffer(
        const uint8_t*             data,
        size_t                     dataBytes,
        Xma2HwCursorInternal&      cur,
        uint32_t                   minOutFrames,
        std::vector<int16_t>&      outPcm)
    {
        outPcm.clear();
        if (!data || dataBytes < 2048u || channels < 1 || channels > 2) {
            cur.reachedEnd = true;
            return false;
        }
        const size_t numPackets = dataBytes / 2048u;
        const uint64_t totalBits64 = static_cast<uint64_t>(numPackets) * 16384ULL;
        constexpr int kPayloadBits = 2044 * 8;
        const auto& tbl = getTables();
        floatOut.clear();
        cur.reachedEnd = false;

        auto availOutputFrames = [&]() -> uint32_t {
            const size_t totalFrames = floatOut.size() / static_cast<size_t>(channels);
            const size_t pendingSkip = static_cast<size_t>(initialSkipSamplesRemaining) +
                                       static_cast<size_t>(cur.subframeSkip) * 128u;
            return (totalFrames > pendingSkip) ? static_cast<uint32_t>(totalFrames - pendingSkip) : 0u;
        };

        const uint32_t targetFrames = (minOutFrames > 0u) ? minOutFrames : static_cast<uint32_t>(kSamplesPerFrame);
        // Guard against malformed infinite loops where zero frames are decoded while looping.
        const uint32_t maxIterations = static_cast<uint32_t>(std::min<size_t>(numPackets * 64u + 64u, 8192u));
        bool anyValidHeader = false;
        uint32_t consecutiveNoFrameLoops = 0u;

        auto triggerLoopWrap = [&](bool trimLastFrame, size_t preFrameFloatSize) -> bool {
            if (cur.loopCount == 0u) {
                return false;
            }
            if (trimLastFrame && floatOut.size() > preFrameFloatSize) {
                const uint32_t keepFrames = (std::min<uint32_t>(cur.loopSubframeEnd, 3u) + 1u) * 128u;
                const size_t keepSamples = static_cast<size_t>(keepFrames) * static_cast<size_t>(channels);
                const size_t emitted = floatOut.size() - preFrameFloatSize;
                if (keepSamples < emitted) {
                    floatOut.resize(preFrameFloatSize + keepSamples);
                }
            }
            if (cur.loopCount != 0xFFu) {
                --cur.loopCount;
            }
            bitBuf.clear();
            bitBufBits = 0;
            cur.subframeSkip += cur.loopSubframeSkip;
            if (cur.loopStartBit >= 32u && static_cast<uint64_t>(cur.loopStartBit) < totalBits64) {
                cur.bitOffset = cur.loopStartBit;
            } else {
                cur.bitOffset = 0u;
            }
            return true;
        };

        for (uint32_t iter = 0u; iter < maxIterations; ++iter) {
            if (availOutputFrames() >= targetFrames) {
                break;
            }
            if (static_cast<uint64_t>(cur.bitOffset) >= totalBits64) {
                if (cur.loopCount > 0u && consecutiveNoFrameLoops < 2u) {
                    ++consecutiveNoFrameLoops;
                    (void)triggerLoopWrap(false, floatOut.size());
                    continue;
                }
                cur.reachedEnd = true;
                break;
            }

            size_t pktIdx = static_cast<size_t>(cur.bitOffset / 16384u);
            int bitInPkt = static_cast<int>(cur.bitOffset % 16384u);
            if (pktIdx >= numPackets) {
                cur.reachedEnd = true;
                break;
            }

            const uint8_t* pkt = data + pktIdx * 2048u;
            int frameCount = 0;
            int firstOff = 0;
            uint32_t skipPackets = 0u;
            readPacketHeader(pkt, frameCount, firstOff, skipPackets);
            anyValidHeader = true;

            // If positioned at a packet boundary (bitInPkt < 32), resolve continuation bits & firstOff.
            if (bitInPkt < 32) {
                if (bitBufBits > 0) {
                    const int takeBits = (firstOff >= kPayloadBits) ? kPayloadBits : firstOff;
                    if (takeBits > 0) {
                        appendBits(pkt + 4, 0, takeBits);
                    }
                    if (bitBufBits >= 15) {
                        BitReaderMSB brSpan{ bitBuf.data(), bitBufBits, 0 };
                        const int flen = static_cast<int>(brSpan.getBits(15));
                        if (flen > 15 && flen != 0x7FFF && flen <= bitBufBits) {
                            const size_t preSize = floatOut.size();
                            if (decodeOneFrame(tbl, brSpan, flen - 15)) {
                                consecutiveNoFrameLoops = 0u;
                            }
                            const int more = (bitBuf[(flen - 1) >> 3] >> (7 - ((flen - 1) & 7))) & 1;
                            bitBuf.clear();
                            bitBufBits = 0;
                            if (more && firstOff < kPayloadBits) {
                                cur.bitOffset = static_cast<uint32_t>(pktIdx * 16384u + 32u + static_cast<size_t>(firstOff));
                            } else {
                                const size_t nextPkt = pktIdx + 1u + static_cast<size_t>(skipPackets);
                                cur.bitOffset = static_cast<uint32_t>(nextPkt * 16384u);
                            }
                            if (cur.loopCount > 0u && cur.loopEndBit >= 32u && cur.bitOffset > cur.loopEndBit) {
                                (void)triggerLoopWrap(true, preSize);
                            }
                            continue;
                        } else if (flen == 0 || flen == 0x7FFF || firstOff < kPayloadBits) {
                            bitBuf.clear();
                            bitBufBits = 0;
                        } else {
                            // Still need more packets for this multi-packet spanning frame.
                            const size_t nextPkt = pktIdx + 1u + static_cast<size_t>(skipPackets);
                            cur.bitOffset = static_cast<uint32_t>(nextPkt * 16384u);
                            continue;
                        }
                    } else if (firstOff < kPayloadBits) {
                        bitBuf.clear();
                        bitBufBits = 0;
                    } else {
                        const size_t nextPkt = pktIdx + 1u + static_cast<size_t>(skipPackets);
                        cur.bitOffset = static_cast<uint32_t>(nextPkt * 16384u);
                        continue;
                    }
                }

                if (firstOff >= kPayloadBits) {
                    const size_t nextPkt = pktIdx + 1u + static_cast<size_t>(skipPackets);
                    cur.bitOffset = static_cast<uint32_t>(nextPkt * 16384u);
                    continue;
                }
                bitInPkt = 32 + firstOff;
                cur.bitOffset = static_cast<uint32_t>(pktIdx * 16384u + static_cast<size_t>(bitInPkt));
            } else if (bitInPkt == 32 && bitBufBits == 0 &&
                       firstOff > 0 && firstOff < kPayloadBits) {
                // Caller initialized w[2] = pktIdx*16384 + 0x20 (start of packet payload) on a packet whose first
                // complete frame starts at firstOff > 0.
                bitInPkt = 32 + firstOff;
                cur.bitOffset = static_cast<uint32_t>(pktIdx * 16384u + static_cast<size_t>(bitInPkt));
            }

            const uint32_t frameStartAbsBit = static_cast<uint32_t>(pktIdx * 16384u + static_cast<size_t>(bitInPkt));
            const int payloadBit = bitInPkt - 32;
            if (payloadBit < 0 || payloadBit >= kPayloadBits) {
                const size_t nextPkt = pktIdx + 1u + static_cast<size_t>(skipPackets);
                cur.bitOffset = static_cast<uint32_t>(nextPkt * 16384u);
                continue;
            }

            // Check if the 15-bit frame length field itself spans the packet boundary.
            if (kPayloadBits - payloadBit < 15) {
                bitBuf.clear();
                bitBufBits = 0;
                appendBits(pkt + 4, payloadBit, kPayloadBits - payloadBit);
                const size_t nextPkt = pktIdx + 1u + static_cast<size_t>(skipPackets);
                cur.bitOffset = static_cast<uint32_t>(nextPkt * 16384u);
                continue;
            }

            BitReaderMSB br{ pkt + 4, kPayloadBits, payloadBit };
            const int flen = static_cast<int>(br.getBits(15));
            if (flen == 0 || flen == 0x7FFF) {
                const size_t nextPkt = pktIdx + 1u + static_cast<size_t>(skipPackets);
                cur.bitOffset = static_cast<uint32_t>(nextPkt * 16384u);
                continue;
            }

            const size_t preFrameFloatSize = floatOut.size();
            uint32_t nextBitOffset = 0u;
            if (payloadBit + flen <= kPayloadBits) {
                if (decodeOneFrame(tbl, br, flen - 15)) {
                    consecutiveNoFrameLoops = 0u;
                }
                const int more = (pkt[4 + ((payloadBit + flen - 1) >> 3)] >> (7 - ((payloadBit + flen - 1) & 7))) & 1;
                if (more) {
                    nextBitOffset = static_cast<uint32_t>(pktIdx * 16384u + 32u + static_cast<size_t>(payloadBit + flen));
                } else {
                    const size_t nextPkt = pktIdx + 1u + static_cast<size_t>(skipPackets);
                    nextBitOffset = static_cast<uint32_t>(nextPkt * 16384u);
                }
            } else {
                // Frame spans across packet boundary (following PacketSkipCount!).
                bitBuf.clear();
                bitBufBits = 0;
                appendBits(pkt + 4, payloadBit, kPayloadBits - payloadBit);
                size_t spanPkt = pktIdx + 1u + static_cast<size_t>(skipPackets);
                bool finishedSpan = false;
                while (spanPkt < numPackets) {
                    const uint8_t* spPtr = data + spanPkt * 2048u;
                    int spFc = 0, spFirstOff = 0;
                    uint32_t spSkip = 0u;
                    readPacketHeader(spPtr, spFc, spFirstOff, spSkip);
                    const int avail = (spFirstOff < kPayloadBits) ? spFirstOff : kPayloadBits;
                    const int need = flen - bitBufBits;
                    const int take = std::min(avail, need);
                    if (take > 0) {
                        appendBits(spPtr + 4, 0, take);
                    }
                    if (bitBufBits >= flen) {
                        BitReaderMSB brSpan{ bitBuf.data(), bitBufBits, 15 };
                        if (decodeOneFrame(tbl, brSpan, flen - 15)) {
                            consecutiveNoFrameLoops = 0u;
                        }
                        const int more = (bitBuf[(flen - 1) >> 3] >> (7 - ((flen - 1) & 7))) & 1;
                        bitBuf.clear();
                        bitBufBits = 0;
                        if (more && spFirstOff < kPayloadBits) {
                            nextBitOffset = static_cast<uint32_t>(spanPkt * 16384u + 32u + static_cast<size_t>(spFirstOff));
                        } else {
                            nextBitOffset = static_cast<uint32_t>((spanPkt + 1u + static_cast<size_t>(spSkip)) * 16384u);
                        }
                        finishedSpan = true;
                        break;
                    }
                    if (spFirstOff < kPayloadBits) {
                        // Truncated/malformed spanning frame: recover cleanly at spFirstOff.
                        bitBuf.clear();
                        bitBufBits = 0;
                        nextBitOffset = static_cast<uint32_t>(spanPkt * 16384u + 32u + static_cast<size_t>(spFirstOff));
                        finishedSpan = true;
                        break;
                    }
                    spanPkt = spanPkt + 1u + static_cast<size_t>(spSkip);
                }
                if (!finishedSpan) {
                    // Spanning frame continues into the next double-buffered input slot (preserve bitBuf!).
                    nextBitOffset = static_cast<uint32_t>(numPackets * 16384u);
                }
            }

            // Check hardware loop end condition (w[0] LoopCount, w[3] LoopStart, w[4] LoopEnd).
            if (cur.loopCount > 0u) {
                const bool hitLoopEnd =
                    (cur.loopEndBit >= 32u &&
                     (frameStartAbsBit == cur.loopEndBit ||
                      (frameStartAbsBit < cur.loopEndBit && nextBitOffset > cur.loopEndBit)));
                if (hitLoopEnd) {
                    (void)triggerLoopWrap(true, preFrameFloatSize);
                    continue;
                }
                if (static_cast<uint64_t>(nextBitOffset) >= totalBits64) {
                    if (consecutiveNoFrameLoops < 2u) {
                        ++consecutiveNoFrameLoops;
                        (void)triggerLoopWrap(cur.loopEndBit >= 32u, preFrameFloatSize);
                        continue;
                    }
                }
            }

            cur.bitOffset = nextBitOffset;
            if (static_cast<uint64_t>(cur.bitOffset) >= totalBits64) {
                cur.reachedEnd = true;
                break;
            }
        }

        if (!anyValidHeader) {
            return false;
        }

        // Consume initial 64-sample hardware priming delay, then any pending SubframeSkipCount * 128 frames.
        size_t skipFrames = 0u;
        const size_t totalDecodedFrames = floatOut.size() / static_cast<size_t>(channels);
        if (initialSkipSamplesRemaining > 0u && totalDecodedFrames > 0u) {
            const size_t initSkip = std::min<size_t>(initialSkipSamplesRemaining, totalDecodedFrames);
            initialSkipSamplesRemaining -= static_cast<uint32_t>(initSkip);
            skipFrames += initSkip;
        }
        while (cur.subframeSkip > 0u && totalDecodedFrames >= skipFrames + 128u) {
            skipFrames += 128u;
            --cur.subframeSkip;
        }

        const size_t skipSamp = skipFrames * static_cast<size_t>(channels);
        const size_t avail = (floatOut.size() > skipSamp) ? (floatOut.size() - skipSamp) : 0u;
        outPcm.resize(avail);
        if (avail != 0u) ConvertPcm16(floatOut.data() + skipSamp, avail, outPcm.data());
        return true;
    }

    bool saveOverlap512(void* out512Bytes) const noexcept {
        if (!out512Bytes || channels < 1 || channels > 2) {
            return false;
        }
        int16_t buf[256]{};
        if (channels == 1) {
            for (int i = 0; i < 256; ++i) {
                const float v = std::clamp(ch[0].out[i] * 32768.0f, -32768.0f, 32767.0f);
                buf[i] = static_cast<int16_t>(std::lrintf(v));
            }
        } else {
            // Store interleaved 128 stereo frames (256 int16s = 512 bytes).
            for (int i = 0; i < 128; ++i) {
                const float v0 = std::clamp(ch[0].out[i * 2] * 32768.0f, -32768.0f, 32767.0f);
                const float v1 = std::clamp(ch[1].out[i * 2] * 32768.0f, -32768.0f, 32767.0f);
                buf[i * 2 + 0] = static_cast<int16_t>(std::lrintf(v0));
                buf[i * 2 + 1] = static_cast<int16_t>(std::lrintf(v1));
            }
        }
        std::memcpy(out512Bytes, buf, sizeof(buf));
        return true;
    }

    bool restoreOverlap512(const void* in512Bytes) noexcept {
        if (!in512Bytes || channels < 1 || channels > 2) {
            return false;
        }
        int16_t buf[256]{};
        std::memcpy(buf, in512Bytes, sizeof(buf));
        bool anyNonZero = false;
        for (int16_t s : buf) {
            if (s != 0) {
                anyNonZero = true;
                break;
            }
        }
        if (!anyNonZero) {
            return false;
        }
        constexpr float kInv32768 = 1.0f / 32768.0f;
        if (channels == 1) {
            for (int i = 0; i < 256; ++i) {
                ch[0].out[i] = static_cast<float>(buf[i]) * kInv32768;
            }
        } else {
            for (int i = 0; i < 128; ++i) {
                const float l = static_cast<float>(buf[i * 2 + 0]) * kInv32768;
                const float r = static_cast<float>(buf[i * 2 + 1]) * kInv32768;
                const float lNext = (i + 1 < 128) ? (static_cast<float>(buf[(i + 1) * 2 + 0]) * kInv32768) : l;
                const float rNext = (i + 1 < 128) ? (static_cast<float>(buf[(i + 1) * 2 + 1]) * kInv32768) : r;
                ch[0].out[i * 2] = l;
                ch[0].out[i * 2 + 1] = 0.5f * (l + lNext);
                ch[1].out[i * 2] = r;
                ch[1].out[i * 2 + 1] = 0.5f * (r + rNext);
            }
        }
        skipFrame = false;
        initialSkipSamplesRemaining = 0u;
        return true;
    }
};

static bool decodeXma2Stream(
    const uint8_t* data,
    size_t dataSize,
    int sampleRate,
    int channels,
    uint32_t declaredSamples,
    std::vector<int16_t>& outPcm) {
    outPcm.clear();
    if (!data || dataSize < 2048 || channels < 1 || channels > 2) return false;
    Xma2StreamState state;
    state.init(sampleRate, channels);
    if (!state.decodePackets(data, dataSize / 2048, outPcm)) {
        return false;
    }
    if (declaredSamples > 0) {
        const size_t maxSamp = static_cast<size_t>(declaredSamples) * static_cast<size_t>(channels);
        if (outPcm.size() > maxSamp) {
            outPcm.resize(maxSamp);
        }
    }
    return !outPcm.empty();
}

} // namespace pc_compat::audio::detail::xma2
#pragma warning(pop)


namespace pc_compat::audio::detail {

struct Xma2StreamHandle {
    xma2::Xma2StreamState state;
};

bool DecodeXma2StreamInt16(const uint8_t* data, size_t dataSize, int sampleRate, int channels, uint32_t declaredSamples, std::vector<int16_t>& outPcm) {
    return xma2::decodeXma2Stream(data, dataSize, sampleRate, channels, declaredSamples, outPcm);
}

Xma2StreamHandle* Xma2StreamCreate(int sampleRate, int channels) noexcept {
    if (sampleRate <= 0 || channels < 1 || channels > 2) {
        return nullptr;
    }
    auto* h = new (std::nothrow) Xma2StreamHandle();
    if (!h) {
        return nullptr;
    }
    try {
        h->state.init(sampleRate, channels);
    } catch (...) {
        delete h;
        return nullptr;
    }
    return h;
}

void Xma2StreamDestroy(Xma2StreamHandle* handle) noexcept {
    delete handle;
}

void Xma2StreamReset(Xma2StreamHandle* handle) noexcept {
    if (handle) {
        handle->state.reset();
    }
}

bool Xma2StreamDecodePacketsInt16(
    Xma2StreamHandle*     handle,
    const uint8_t*        data,
    size_t                packetCount,
    std::vector<int16_t>& outPcm)
{
    if (!handle || !data || packetCount == 0u) {
        outPcm.clear();
        return false;
    }
    return handle->state.decodePackets(data, packetCount, outPcm);
}

bool Xma2StreamDecodeHardwareInt16(
    Xma2StreamHandle*     handle,
    const uint8_t*        bufferData,
    size_t                bufferBytes,
    Xma2HwCursorInternal& cursor,
    uint32_t              minOutputFrames,
    std::vector<int16_t>& outPcm)
{
    if (!handle || !bufferData || bufferBytes < 2048u) {
        outPcm.clear();
        cursor.reachedEnd = true;
        return false;
    }
    return handle->state.decodeHardwareBuffer(bufferData, bufferBytes, cursor, minOutputFrames, outPcm);
}

bool Xma2StreamSaveOverlap512(const Xma2StreamHandle* handle, void* out512Bytes) noexcept {
    if (!handle) {
        return false;
    }
    return handle->state.saveOverlap512(out512Bytes);
}

bool Xma2StreamRestoreOverlap512(Xma2StreamHandle* handle, const void* in512Bytes) noexcept {
    if (!handle) {
        return false;
    }
    return handle->state.restoreOverlap512(in512Bytes);
}

} // namespace pc_compat::audio::detail
