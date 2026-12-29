// The names of the VPI's types and type properties: vpi_get_str(vpiType, ...) and its like (IEEE 1364-2005 26.3.2).
#include <cstdint>
#include <span>
#include <utility>

#include "vpi.h"

namespace vams::vpi {

namespace {
// A constant and its name.
#define N(c) \
  { c, #c }
static const std::pair<int32_t, const char*> kTypeNames[] = {
    N(vpiAlways),
    N(vpiAssignStmt),
    N(vpiAssignment),
    N(vpiBegin),
    N(vpiCase),
    N(vpiCaseItem),
    N(vpiConstant),
    N(vpiContAssign),
    N(vpiDeassign),
    N(vpiDefParam),
    N(vpiDelayControl),
    N(vpiDisable),
    N(vpiEventControl),
    N(vpiEventStmt),
    N(vpiFor),
    N(vpiForce),
    N(vpiForever),
    N(vpiFork),
    N(vpiFuncCall),
    N(vpiFunction),
    N(vpiGate),
    N(vpiIf),
    N(vpiIfElse),
    N(vpiInitial),
    N(vpiIntegerVar),
    N(vpiStringVar),
    N(vpiInterModPath),
    N(vpiIterator),
    N(vpiIODecl),
    N(vpiMemory),
    N(vpiMemoryWord),
    N(vpiModPath),
    N(vpiModule),
    N(vpiNamedBegin),
    N(vpiNamedEvent),
    N(vpiNamedFork),
    N(vpiNet),
    N(vpiNetBit),
    N(vpiNullStmt),
    N(vpiOperation),
    N(vpiParamAssign),
    N(vpiParameter),
    N(vpiPartSelect),
    N(vpiPathTerm),
    N(vpiPort),
    N(vpiPortBit),
    N(vpiPrimTerm),
    N(vpiRealVar),
    N(vpiReg),
    N(vpiRegBit),
    N(vpiRelease),
    N(vpiRepeat),
    N(vpiRepeatControl),
    N(vpiSchedEvent),
    N(vpiSpecParam),
    N(vpiSwitch),
    N(vpiSysFuncCall),
    N(vpiSysTaskCall),
    N(vpiTableEntry),
    N(vpiTask),
    N(vpiTaskCall),
    N(vpiTchk),
    N(vpiTchkTerm),
    N(vpiTimeVar),
    N(vpiTimeQueue),
    N(vpiUdp),
    N(vpiUdpDefn),
    N(vpiUserSystf),
    N(vpiVarSelect),
    N(vpiWait),
    N(vpiWhile),
    N(vpiAttribute),
    N(vpiBitSelect),
    N(vpiCallback),
    N(vpiDelayTerm),
    N(vpiDelayDevice),
    N(vpiFrame),
    N(vpiGateArray),
    N(vpiModuleArray),
    N(vpiPrimitiveArray),
    N(vpiNetArray),
    N(vpiRange),
    N(vpiRegArray),
    N(vpiSwitchArray),
    N(vpiUdpArray),
    N(vpiContAssignBit),
    N(vpiNamedEventArray),
    N(vpiIndexedPartSelect),
    N(vpiGenScopeArray),
    N(vpiGenScope),
    N(vpiGenVar),
    N(vpiQuantity),
    N(vpiBranch),
    N(vpiNode),
    N(vpiDiscipline),
    N(vpiNature),
    N(vpiAnalog),
    N(vpiContrib),
    N(vpiAccessFunc),
};

}  // namespace

const char* typeConstantName(int32_t property, int32_t value) {
  struct Name {
    int32_t value;
    const char* name;
  };
  static const Name net[] = {N(vpiWire),   N(vpiWand),   N(vpiWor),   N(vpiTri),     N(vpiTri0),    N(vpiTri1),
                             N(vpiTriReg), N(vpiTriAnd), N(vpiTriOr), N(vpiSupply1), N(vpiSupply0), N(vpiUwire)};
  static const Name op[] = {
      N(vpiMinusOp),       N(vpiPlusOp),        N(vpiNotOp),       N(vpiBitNegOp),      N(vpiUnaryAndOp),
      N(vpiUnaryNandOp),   N(vpiUnaryOrOp),     N(vpiUnaryNorOp),  N(vpiUnaryXorOp),    N(vpiUnaryXNorOp),
      N(vpiSubOp),         N(vpiDivOp),         N(vpiModOp),       N(vpiEqOp),          N(vpiNeqOp),
      N(vpiCaseEqOp),      N(vpiCaseNeqOp),     N(vpiGtOp),        N(vpiGeOp),          N(vpiLtOp),
      N(vpiLeOp),          N(vpiLShiftOp),      N(vpiRShiftOp),    N(vpiAddOp),         N(vpiMultOp),
      N(vpiLogAndOp),      N(vpiLogOrOp),       N(vpiBitAndOp),    N(vpiBitOrOp),       N(vpiBitXorOp),
      N(vpiBitXNorOp),     N(vpiConditionOp),   N(vpiConcatOp),    N(vpiMultiConcatOp), N(vpiEventOrOp),
      N(vpiNullOp),        N(vpiListOp),        N(vpiMinTypMaxOp), N(vpiPosedgeOp),     N(vpiNegedgeOp),
      N(vpiArithLShiftOp), N(vpiArithRShiftOp), N(vpiPowerOp)};
  static const Name prim[] = {
      N(vpiAndPrim),    N(vpiNandPrim),     N(vpiNorPrim),      N(vpiOrPrim),     N(vpiXorPrim),     N(vpiXnorPrim),
      N(vpiBufPrim),    N(vpiNotPrim),      N(vpiBufif0Prim),   N(vpiBufif1Prim), N(vpiNotif0Prim),  N(vpiNotif1Prim),
      N(vpiNmosPrim),   N(vpiPmosPrim),     N(vpiCmosPrim),     N(vpiRnmosPrim),  N(vpiRpmosPrim),   N(vpiRcmosPrim),
      N(vpiRtranPrim),  N(vpiRtranif0Prim), N(vpiRtranif1Prim), N(vpiTranPrim),   N(vpiTranif0Prim), N(vpiTranif1Prim),
      N(vpiPullupPrim), N(vpiPulldownPrim), N(vpiSeqPrim),      N(vpiCombPrim)};
  static const Name tchk[] = {N(vpiSetup),    N(vpiHold),     N(vpiPeriod),   N(vpiWidth),
                              N(vpiSkew),     N(vpiRecovery), N(vpiNoChange), N(vpiSetupHold),
                              N(vpiFullskew), N(vpiRecrem),   N(vpiRemoval),  N(vpiTimeskew)};
#undef N
  auto find = [&](std::span<const Name> list) -> const char* {
    for (const Name& n : list)
      if (n.value == value) return n.name;
    return nullptr;
  };
  return property == vpiOpType     ? find(op)
         : property == vpiPrimType ? find(prim)
         : property == vpiTchkType ? find(tchk)
                                   : find(net);
}

const char* typeName(int32_t type) {
  for (const auto& [v, n] : kTypeNames)
    if (v == type) return n;
  return nullptr;
}

}  // namespace vams::vpi
