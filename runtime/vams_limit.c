/* $limit (LRM 9.17.3) of the node kernels: SPICE's limiting functions, and vams_dev_limit, which applies the one a call
 * names, the simulator's own where it gave one. */
#include <math.h>
#include <string.h>

#include "vams_device.h"
#include "vams_gm.h"

/* SPICE3's junction voltage limiting (DEVpnjlim). */
double vams_dev_pnjlim(bool init, bool* check, double vnew, double vold, double vt, double vcrit) {
  if (init) {
    *check = true;
    return vcrit;
  }
  *check = false;
  if (vnew > vcrit && fabs(vnew - vold) > vt + vt) {
    if (vold > 0.0) {
      double arg = 1.0 + (vnew - vold) / vt;
      vnew = arg > 0.0 ? vold + vt * vams_gm_log(arg) : vcrit;
    } else {
      vnew = vt * vams_gm_log(vnew / vt);
    }
    *check = true;
  }
  return vnew;
}
/* SPICE3's gate voltage limiting of a FET (DEVfetlim). */
double vams_dev_fetlim(bool init, bool* check, double vnew, double vold, double vto) {
  if (init) {
    *check = true;
    return vto;
  }
  double in = vnew;
  double vtsthi = fabs(2.0 * (vold - vto)) + 2.0, vtstlo = vtsthi / 2.0 + 2.0, vtox = vto + 3.5, delv = vnew - vold;
  if (vold >= vto) {
    if (vold >= vtox) {
      if (delv <= 0.0) {
        if (vnew >= vtox) {
          if (-delv > vtstlo) vnew = vold - vtstlo;
        } else if (vnew < vto + 2.0) {
          vnew = vto + 2.0;
        }
      } else if (delv >= vtsthi) {
        vnew = vold + vtsthi;
      }
    } else if (delv <= 0.0) {
      if (vnew < vto - 0.5) vnew = vto - 0.5;
    } else if (vnew > vto + 4.0) {
      vnew = vto + 4.0;
    }
  } else if (delv <= 0.0) {
    if (-delv > vtsthi) vnew = vold - vtsthi;
  } else {
    double vtemp = vto + 0.5;
    if (vnew <= vtemp) {
      if (delv > vtstlo) vnew = vold + vtstlo;
    } else {
      vnew = vtemp;
    }
  }
  *check = vnew != in;
  return vnew;
}
/* SPICE3's drain-source voltage limiting (DEVlimvds). */
double vams_dev_limvds(bool init, bool* check, double vnew, double vold) {
  if (init) {
    *check = true;
    return 0.0;
  }
  double in = vnew;
  if (vold >= 3.5) {
    if (vnew > vold) {
      if (vnew > 3.0 * vold + 2.0) vnew = 3.0 * vold + 2.0;
    } else if (vnew < 3.5 && vnew < 2.0) {
      vnew = 2.0;
    }
  } else if (vnew > vold) {
    if (vnew > 4.0) vnew = 4.0;
  } else if (vnew < -0.5) {
    vnew = -0.5;
  }
  *check = vnew != in;
  return vnew;
}
/* ngspice's logarithmic limiting (DEVlimitlog). */
double vams_dev_limitlog(bool init, bool* check, double vnew, double vold, double lim_tol) {
  if (init) {
    *check = true;
    return 0.0;
  }
  *check = false;
  if (isnan(vnew) || isnan(vold)) {
    *check = true;
    return 0.0;
  }
  if (vnew > vold + lim_tol) {
    vnew = vold + lim_tol + vams_gm_log10((vnew - vold) / lim_tol);
    *check = true;
  } else if (vnew < vold - lim_tol) {
    vnew = vold - lim_tol - vams_gm_log10((vold - vnew) / lim_tol);
    *check = true;
  }
  return vnew;
}

/* Behind the function's own arguments a call may have a sign, in whose frame it limits (SPICE's `type`: a PMOS transistor is
 * limited as an NMOS one of the opposite voltages), and the value that a cold start begins at (NaN: the voltage itself). A channel
 * is limited in the frame it was in, for source and drain change places. So does --emit=core (docs/core.md). */
double vams_dev_limit(vams_env* env, uint32_t site, uint32_t kind, double access, const double* args, uint32_t nargs) {
  double v = access;
  if (env && (env->lim_flags & (VAMS_LIM_INIT | VAMS_LIM_ENABLE)) && kind < VAMS_LIM_KINDS) {
    static const uint32_t needs[VAMS_LIM_KINDS] = {2, 1, 0, 1};
    bool init = (env->lim_flags & VAMS_LIM_INIT) != 0, check = false;
    double old = env->lim_prev ? env->lim_prev[site] : 0.0;
    void* f = env->lim_fns ? env->lim_fns[kind] : NULL;
    if (nargs >= needs[kind]) {
      const uint32_t more = nargs - needs[kind];
      double sign = more > 0 && args[needs[kind]] < 0.0 ? -1.0 : 1.0;
      if (more > 0 && kind == VAMS_LIM_LIMVDS && !init && old != 0.0) sign = old < 0.0 ? -1.0 : 1.0;
      const double vnew = sign * access;
      old *= sign;
      /* the simulator's function if it gave one (an object pointer converted as POSIX allows) */
      vams_dev_pnjlim_fn* pnj = vams_dev_pnjlim;
      vams_dev_fetlim_fn* fet = vams_dev_fetlim;
      vams_dev_limvds_fn* vds = vams_dev_limvds;
      vams_dev_limitlog_fn* lg = vams_dev_limitlog;
      if (f) {
        if (kind == VAMS_LIM_PNJLIM)
          memcpy(&pnj, &f, sizeof f);
        else if (kind == VAMS_LIM_FETLIM)
          memcpy(&fet, &f, sizeof f);
        else if (kind == VAMS_LIM_LIMVDS)
          memcpy(&vds, &f, sizeof f);
        else
          memcpy(&lg, &f, sizeof f);
      }
      if (init && more > 1) {
        v = args[needs[kind] + 1];
        check = !isnan(v);
      } else {
        switch (kind) {
          case VAMS_LIM_PNJLIM: v = pnj(init, &check, vnew, old, args[0], args[1]); break;
          case VAMS_LIM_FETLIM: v = fet(init, &check, vnew, old, args[0]); break;
          case VAMS_LIM_LIMVDS: v = vds(init, &check, vnew, old); break;
          default: v = lg(init, &check, vnew, old, args[0]); break;
        }
      }
      v = isnan(v) ? access : sign * v;
      if (check || v != access) env->limited = 1;
    }
  }
  if (env && env->lim_next) env->lim_next[site] = v;
  return v;
}

/* vams_dev_limit for one function, its arguments in registers. */
#define VAMS_LIMIT_WITH(name, kind, parameters, ...)                                                                   \
  double vams_dev_limit_##name parameters {                                                                            \
    const uint32_t how = env->lim_flags & (VAMS_LIM_INIT | VAMS_LIM_ENABLE);                                           \
    double v = access;                                                                                                 \
    if (how) {                                                                                                         \
      vams_dev_##name##_fn* limit = vams_dev_##name;                                                                   \
      void* given =                                                                                                    \
          env->lim_fns ? env->lim_fns[kind] : NULL; /* the simulator's (an object pointer, as POSIX allows) */         \
      bool check = false;                                                                                              \
      if (given) memcpy(&limit, &given, sizeof given);                                                                 \
      v = limit((how & VAMS_LIM_INIT) != 0, &check, access, env->lim_prev ? env->lim_prev[site] : 0.0, ##__VA_ARGS__); \
      if (isnan(v)) v = access;                                                                                        \
      if (check || v != access) env->limited = 1;                                                                      \
    }                                                                                                                  \
    if (env->lim_next) env->lim_next[site] = v;                                                                        \
    return v;                                                                                                          \
  }
VAMS_LIMIT_WITH(pnjlim, VAMS_LIM_PNJLIM, (vams_env * env, uint32_t site, double access, double vt, double vcrit), vt,
                vcrit)
VAMS_LIMIT_WITH(fetlim, VAMS_LIM_FETLIM, (vams_env * env, uint32_t site, double access, double vto), vto)
VAMS_LIMIT_WITH(limvds, VAMS_LIM_LIMVDS, (vams_env * env, uint32_t site, double access))
VAMS_LIMIT_WITH(limitlog, VAMS_LIM_LIMITLOG, (vams_env * env, uint32_t site, double access, double tol), tol)

double vams_dev_limited(vams_env* env, uint32_t site, uint32_t kind, double access, const double* args,
                        uint32_t nargs) {
  return env->lim_next ? env->lim_next[site] : vams_dev_limit(env, site, kind, access, args, nargs);
}
