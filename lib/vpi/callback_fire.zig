//! The callbacks the session fires at the run's phases and events:
//! §12.31.4's end of compile, start and end of simulation, cbPLIError.
//! Stub until cards V1 (phase reasons), V3 (every other reason) and V9b (the
//! analog reasons): nothing fires.
//! Cites: VAMS-2023 §12.31.4.
//!
//! Contents:
//! - `pub fn endOfCompile() void`
//! - `pub fn startOfSimulation() void`
//! - `pub fn endOfSimulation() void`
//! - `pub fn pliError() void`

/// §12.31.4 cbEndOfCompile. Stub.
pub fn endOfCompile() void {}

/// §12.31.4 cbStartOfSimulation. Stub.
pub fn startOfSimulation() void {}

/// §12.31.4 cbEndOfSimulation. Stub.
pub fn endOfSimulation() void {}

/// §12.31.4 cbPLIError, after a routine recorded its error. Stub.
pub fn pliError() void {}
