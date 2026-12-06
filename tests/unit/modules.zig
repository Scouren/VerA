//! Every module of `build.zig`'s `module_specs`, `pub` so `tests/unit.zig`'s
//! `refAllDecls` reaches each one. Clauses: none (build wiring).
//!
//! Contents:
//! - `pub const contract`
//! - `pub const vams`, `intern_pool`, `air`, `std_kernels`, `std_sim`, `sema`, `link`, `codegen`, `comp`

pub const contract = @import("contract");
pub const vams = @import("vams");
pub const intern_pool = @import("intern_pool");
pub const air = @import("air");
pub const std_kernels = @import("std_kernels");
pub const std_sim = @import("std_sim");
pub const sema = @import("sema");
pub const link = @import("link");
pub const codegen = @import("codegen");
pub const comp = @import("comp");
