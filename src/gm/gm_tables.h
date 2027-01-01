// Written by tools/gen/gm_tables.py; do not edit.
#pragma once
#include <cstdint>
namespace vams::gm::tab {
// exp: 2^(j / 16) = kExpT[j] (1 + kExpTail[j]); |r| <= ln 2 / 32
inline constexpr double kExpT[16] = {
    0x1.0000000000000p+0, 0x1.0b5586cf9890fp+0, 0x1.172b83c7d517bp+0, 0x1.2387a6e756238p+0,
    0x1.306fe0a31b715p+0, 0x1.3dea64c123422p+0, 0x1.4bfdad5362a27p+0, 0x1.5ab07dd485429p+0,
    0x1.6a09e667f3bcdp+0, 0x1.7a11473eb0187p+0, 0x1.8ace5422aa0dbp+0, 0x1.9c49182a3f090p+0,
    0x1.ae89f995ad3adp+0, 0x1.c199bdd85529cp+0, 0x1.d5818dcfba487p+0, 0x1.ea4afa2a490dap+0,
};
inline constexpr double kExpTail[16] = {
    0x0.0p+0, 0x1.79aa65d837b6dp-54, -0x1.01b15eaa59348p-55, 0x1.68efde3a8a894p-54,
    0x1.34d754db0abb6p-55, 0x1.59f48a72a4c6dp-55, 0x1.690cebb7aafb0p-56, 0x1.063e1e21c5409p-54,
    -0x1.3b3efbf5e2228p-54, -0x1.b32dcb94da51dp-56, 0x1.db72fc1f0eab4p-55, 0x1.1affc2b91ce27p-56,
    0x1.c1a7792cb3387p-55, 0x1.36eae30af0cb3p-56, 0x1.4a385a63d07a7p-56, -0x1.ff7128fd391f0p-55,
};
inline constexpr double kInvLn2x16 = 0x1.71547652b82fep+4;
inline constexpr double kLn2o16Hi = 0x1.62e42fefa0000p-5;
inline constexpr double kLn2o16Lo = 0x1.cf79abc9e0000p-44;
inline constexpr double kExpP[6] = {
    0x1.0000000000004p-1, 0x1.5555555555559p-3, 0x1.555555547f6bbp-5, 0x1.111111107d910p-7,
    0x1.6c18417729aa5p-10, 0x1.a01b9e8906a5ep-13,
};
inline constexpr double kSinhR[3] = {
    0x1.5555555555558p-3, 0x1.11111110a17e3p-7, 0x1.a01b6dfe900d5p-13,
};
inline constexpr double kCoshR[3] = {
    0x1.0000000000004p-1, 0x1.555555547f587p-5, 0x1.6c1841841bd86p-10,
};
// log: x = 2^k z, z in [0.669677734375, 1.33935546875), c = kLogC[i] (8 significant bits): r = z c - 1, |r| <= 0.02979
inline constexpr uint64_t kLogOff = 0x3fe56e0000000000;
inline constexpr double kLogC[16] = {
    0x1.7600000000000p+0, 0x1.6600000000000p+0, 0x1.5600000000000p+0, 0x1.4800000000000p+0,
    0x1.3c00000000000p+0, 0x1.3000000000000p+0, 0x1.2600000000000p+0, 0x1.1c00000000000p+0,
    0x1.1200000000000p+0, 0x1.0800000000000p+0, 0x1.0000000000000p+0, 0x1.e400000000000p-1,
    0x1.c800000000000p-1, 0x1.b000000000000p-1, 0x1.9c00000000000p-1, 0x1.8800000000000p-1,
};
inline constexpr double kLogHi[16] = {   // -ln c to 2^-42
    -0x1.842d1da1e9000p-2, -0x1.5767717456000p-2, -0x1.2895a13de8000p-2, -0x1.fb9186d5e4000p-3,
    -0x1.af3c94e80c000p-3, -0x1.5ff3070a7a000p-3, -0x1.1b72ad52f6000p-3, -0x1.a926d3a4ac000p-4,
    -0x1.16536eea38000p-4, -0x1.f829b0e780000p-6, 0x0.0p+0, 0x1.ccb73cddd8000p-5,
    0x1.da72763844000p-4, 0x1.5bf406b544000p-3, 0x1.bd087383be000p-3, 0x1.1178e8227e000p-2,
};
inline constexpr double kLogLo[16] = {
    0x1.3a2db13ae687cp-44, 0x1.64ead9524d7cap-44, -0x1.a8d7ad24c13f0p-44, 0x1.d572aab993c87p-47,
    0x1.a4e633fcd9066p-52, 0x1.8586f183bebf2p-44, -0x1.e80a41811a396p-45, -0x1.563650bd22a9cp-44,
    0x1.47c5e768fa309p-46, -0x1.980267c7e09e4p-45, 0x0.0p+0, 0x1.965c36e09f5fep-44,
    0x1.a89401fa71733p-46, -0x1.27023eb68981cp-46, -0x1.d4bc4595412b6p-45, 0x1.1ef78ce2d07f2p-44,
};
// Without a table: e^r = 1 + r + r^2 P(r) for |r| <= ln 2 / 2, and ln((1 + s) / (1 - s)) = 2 s + s z R(z) with z = s^2 for
// |s| <= 3 - 2 sqrt 2. Interpolated at the zeros of the Chebyshev polynomials: 1.5e-17 and 1e-18 off.
inline constexpr double kLn2 = 0x1.62e42fefa39efp-1, kLn2Rest = 0x1.abc9e3b39803fp-56, kInvLn2 = 0x1.71547652b82fep+0;
inline constexpr uint64_t kRootHalf = 0x3fe6a09e667f3bcd;
inline constexpr double kExpStraight[10] = {
    0x1.0000000000001p-1,  0x1.5555555555556p-3,  0x1.5555555553d4fp-5,  0x1.11111111109adp-7,  0x1.6c16c17893833p-10,
    0x1.a01a01a7c8d47p-13, 0x1.a019b8ef67c6cp-16, 0x1.71de0d9c145d0p-19, 0x1.2891a8c1d838dp-22, 0x1.af38d53857513p-26,
};
inline constexpr double kLogStraight[7] = {
    0x1.5555555555558p-1, 0x1.9999999995273p-2, 0x1.2492492dfd86cp-2, 0x1.c71c62d5e53e0p-3,
    0x1.7462b91b8df65p-3, 0x1.39fdcceb4bb45p-3, 0x1.2b5f68a50d903p-3,
};
inline constexpr double kLn2Hi = 0x1.62e42fefa3800p-1;
inline constexpr double kLn2Lo = 0x1.ef35793c76800p-45;
inline constexpr double kLogP[7] = {   // ln(1 + r) = r - r^2 / 2 + r^3 P(r)
    0x1.5555555555500p-2, -0x1.000000004d35ep-2, 0x1.9999999b61706p-3, -0x1.5555477e98527p-3,
    0x1.249232b9b2699p-3, -0x1.005f85a014f49p-3, 0x1.c7f898077e932p-4,
};
inline constexpr double kLogQ[10] = {   // the same, for pow
    0x1.5555555555555p-2, -0x1.0000000000000p-2, 0x1.9999999999743p-3, -0x1.5555555555071p-3,
    0x1.249249278aa83p-3, -0x1.00000004b446ep-3, 0x1.c71c3d2e448f5p-4, -0x1.99995663ff2c1p-4,
    0x1.75304bde4d01ep-4, -0x1.563826d4e3ec8p-4,
};
inline constexpr double kInvLn10Hi = 0x1.bcb7b1526e50ep-2;
inline constexpr double kInvLn10Lo = 0x1.95355baaafad3p-57;
// sin, cos, tan: x = n pi / 2 + r
inline constexpr double kPio2_1 = 0x1.921fb54442d18p+0;
inline constexpr double kPio2_2 = 0x1.1a62633145c07p-54;
inline constexpr double kPio2_3 = -0x1.f1976b7ed8fbcp-110;
inline constexpr double k2oPi = 0x1.45f306dc9c883p-1;
inline constexpr double kPio2Hi = 0x1.921fb54442d18p+0;
inline constexpr double kPio2Lo = 0x1.1a62633145c07p-54;
inline constexpr double kSinP[6] = {
    -0x1.5555555555549p-3, 0x1.111111110f880p-7, -0x1.a01a019c12616p-13, 0x1.71de35786a2d4p-19,
    -0x1.ae5e66cbf6b0ap-26, 0x1.5d932c7de9a0cp-33,
};
inline constexpr double kCosP[6] = {
    0x1.555555555554cp-5, -0x1.6c16c16c15184p-10, 0x1.a01a019cb2689p-16, -0x1.27e4f80a712a3p-22,
    0x1.1ee9ec43c9724p-29, -0x1.8faeccf889ddep-37,
};
inline constexpr double kTanP[9] = {
    0x1.5555555555575p-2, 0x1.111111110d1cfp-3, 0x1.ba1ba1bf9a0f7p-5, 0x1.664f46a43bd36p-6,
    0x1.226e914a0a6ecp-7, 0x1.d6be8ec37c29dp-9, 0x1.7f24cb9dc6b98p-10, 0x1.2517806e4525ep-11,
    0x1.58d6dd80a8eafp-12,
};
// 2 / pi: 64 zero bits, then its fraction, as overlapping pairs of 32-bit words
inline constexpr uint64_t k2oPiBits[39] = {
    0x0000000000000000, 0x00000000a2f9836e, 0xa2f9836e4e441529, 0x4e441529fc2757d1,
    0xfc2757d1f534ddc0, 0xf534ddc0db629599, 0xdb6295993c439041, 0x3c439041fe5163ab,
    0xfe5163abdebbc561, 0xdebbc561b7246e3a, 0xb7246e3a424dd2e0, 0x424dd2e006492eea,
    0x06492eea09d1921c, 0x09d1921cfe1deb1c, 0xfe1deb1cb129a73e, 0xb129a73ee88235f5,
    0xe88235f52ebb4484, 0x2ebb4484e99c7026, 0xe99c7026b45f7e41, 0xb45f7e413991d639,
    0x3991d639835339f4, 0x835339f49c845f8b, 0x9c845f8bbdf9283b, 0xbdf9283b1ff897ff,
    0x1ff897ffde05980f, 0xde05980fef2f118b, 0xef2f118b5a0a6d1f, 0x5a0a6d1f6d367ecf,
    0x6d367ecf27cb09b7, 0x27cb09b74f463f66, 0x4f463f669e5fea2d, 0x9e5fea2d7527bac7,
    0x7527bac7ebe5f17b, 0xebe5f17b3d0739f7, 0x3d0739f78a5292ea, 0x8a5292ea6bfb5fb1,
    0x6bfb5fb11f8d5d08, 0x1f8d5d0856033046, 0x56033046fc7b6bab,
};
// asin x = x + x^3 P(x^2), |x| <= 1/2
inline constexpr double kAsinP[14] = {
    0x1.5555555555553p-3, 0x1.3333333333a5cp-4, 0x1.6db6db6d46f14p-5, 0x1.f1c71ca8faa82p-6,
    0x1.6e8b9ad9a2f25p-6, 0x1.1c4f876b2097ap-6, 0x1.c980aa6a73a41p-7, 0x1.7ba6474946dabp-7,
    0x1.36b4bd3580cb3p-7, 0x1.484e25d820f34p-7, 0x1.557cc16b7030bp-11, 0x1.97d9d139075d7p-6,
    -0x1.add54799377dcp-6, 0x1.1402769db34f9p-5,
};
// atan x = atan c + atan((x - c) / (1 + x c)); i = the lowest exponent bits and the first bit of the mantissa of x in [1/16, 16)
inline constexpr double kAtanC[16] = {
    0x1.3800000000000p+1, 0x1.b800000000000p+1, 0x1.3000000000000p+2, 0x1.b800000000000p+2,
    0x1.3000000000000p+3, 0x0.0p+0, 0x0.0p+0, 0x1.c000000000000p-4,
    0x1.4000000000000p-3, 0x1.c000000000000p-3, 0x1.4000000000000p-2, 0x1.c000000000000p-2,
    0x1.4000000000000p-1, 0x1.c000000000000p-1, 0x1.3800000000000p+0, 0x1.b800000000000p+0,
};
inline constexpr double kAtanHi[16] = {
    0x1.2e75728833a54p+0, 0x1.49a6be20c3a52p+0, 0x1.5d013c41adabdp+0, 0x1.6d2595b4f5943p+0,
    0x1.77467e364f601p+0, 0x1.921fb54442d18p+0, 0x0.0p+0, 0x1.be39ebe6f07c3p-4,
    0x1.3d6eee8c6626cp-3, 0x1.b90d7529260a2p-3, 0x1.362773707ebccp-2, 0x1.a64eec3cc23fdp-2,
    0x1.1e00babdefeb4p-1, 0x1.700a7c5784634p-1, 0x1.c470abf2d3d01p-1, 0x1.0b39f4eca23aep+0,
};
inline constexpr double kAtanLo[16] = {
    0x1.16e3ef7326bdap-56, 0x1.61f86cbdae1abp-54, 0x1.f82bba194dd5dp-54, 0x1.6d3e45139467ep-54,
    -0x1.bfda44f3537b8p-54, 0x1.1a62633145c07p-54, 0x0.0p+0, 0x1.f7b8f29a05987p-58,
    0x1.61a3b0ce9281bp-57, 0x1.17b10d2e0e5abp-61, -0x1.963a544b672d8p-57, -0x1.24dec1b50b7ffp-56,
    -0x1.928df287a668fp-58, -0x1.8c34d25aadef6p-56, 0x1.6a61dbf199479p-56, 0x1.25934545c016cp-54,
};
inline constexpr double kPiHi = 0x1.921fb54442d18p+1;
inline constexpr double kPiLo = 0x1.1a62633145c07p-53;
inline constexpr double kAtanP[6] = {
    -0x1.555555555553bp-2, 0x1.9999999984bc2p-3, -0x1.249248f7cd1a2p-3, 0x1.c71c196496bc3p-4,
    -0x1.7430ebe259690p-4, 0x1.302dee6f78687p-4,
};
// sinh x = x + x^3 P(x^2), |x| <= 0.35; expm1 x = x + x^2 / 2 + x^3 P(x), |x| <= 0.17
inline constexpr double kSinhP[5] = {
    0x1.555555555555bp-3, 0x1.111111110ed54p-7, 0x1.a01a01b3eeab0p-13, 0x1.71dded8200192p-19,
    0x1.af727f2544a08p-26,
};
inline constexpr double kExpm1P[8] = {
    0x1.5555555555529p-3, 0x1.555555555552dp-5, 0x1.111111114ace5p-7, 0x1.6c16c16c5ff26p-10,
    0x1.a019fbbafe198p-13, 0x1.a019fbe9f2849p-16, 0x1.721ae8342ac37p-19, 0x1.2814c857124adp-22,
};
}  // namespace vams::gm::tab
