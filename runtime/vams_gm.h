/* The math functions of vamsc: one implementation for the constant folder, the reference
 * interpreter, the run-time libraries and compiled kernels (src/gm/gm_kernels.h), the same
 * bits everywhere. Special values as in C99 annex F; errors below 1 ulp
 * (docs/notes/mathlib.md). */
#ifndef VAMS_GM_H
#define VAMS_GM_H
#ifdef __cplusplus
extern "C" {
#endif
double vams_gm_exp(double x);
double vams_gm_expm1(double x);
double vams_gm_log(double x); /* natural */
double vams_gm_log10(double x);
double vams_gm_log1p(double x);
double vams_gm_pow(double x, double y);
double vams_gm_fmod(double x, double y); /* exact */
double vams_gm_sin(double x);
double vams_gm_cos(double x);
double vams_gm_tan(double x);
double vams_gm_asin(double x);
double vams_gm_acos(double x);
double vams_gm_atan(double x);
double vams_gm_atan2(double y, double x);
double vams_gm_sinh(double x);
double vams_gm_cosh(double x);
double vams_gm_tanh(double x);
double vams_gm_asinh(double x);
double vams_gm_acosh(double x);
double vams_gm_atanh(double x);
double vams_gm_hypot(double x, double y);
/* Tests: 1 makes the functions compute without the CPU's fused multiply-add (the same bits). */
void vams_gm_software(int on);
#ifdef __cplusplus
}
#endif
#endif
