//! The one test compilation that imports every module (`modules`, and
//! `refAllDecls` over all of them: Zig analyses lazily, so an unreferenced
//! `pub` decl is otherwise never type-checked), the unit tests that reach a
//! module only through its public API (one namespace per module; a test of a
//! file's private declarations stays beside that file), and the claim that
//! spans modules neither of which imports the other: `exhaustive_tests`.
//!
//! Each namespace is its own file, `unit/<namespace>.zig`, named as the
//! namespace so its tests keep their names (`unit.kernel_tests.test...`);
//! it keeps its own imports. This file declares only the namespaces and the
//! test below.
//!
//! Contents:
//! - `pub const fuzz_targets`
//! - `pub const kernel_tests`
//! - `pub const integer_tests`
//! - `pub const oom_tests`
//! - `pub const ulp_tests`
//! - `pub const contract_tests`

/// Every module, `pub` so the `refAllDecls` test below reaches each one.
pub const modules = @import("unit/modules.zig");

/// The in-process fuzz targets, replayed with seeded inputs by zrunner's
/// `fuzz`; their own root for `zig build fuzz`.
pub const fuzz_targets = @import("fuzz.zig");

pub const kernel_tests = @import("unit/kernel_tests.zig");
pub const integer_tests = @import("unit/integer_tests.zig");
pub const exhaustive_tests = @import("unit/exhaustive_tests.zig");
pub const oom_tests = @import("unit/oom_tests.zig");
pub const ulp_tests = @import("unit/ulp_tests.zig");

/// `contract`'s public functions, as a host calls them; a test of a
/// contract file's private declarations stays beside that file.
pub const contract_tests = @import("unit/contract_tests.zig");

test {
    @import("std").testing.refAllDecls(@This());
    @import("std").testing.refAllDecls(modules);
}
