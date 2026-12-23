/* vpi_user.h: the Verilog Procedural Interface of vamsc.
 *
 * IEEE 1364-2005 clauses 26 and 27 (the object model and the routines) with the
 * constants, structures and routine declarations of its Annex G, and the analog
 * extensions of the Verilog-AMS LRM 2023 clauses 11 and 12. A VPI application
 * includes this file, is built as a shared library and is loaded into a run:
 *
 *     cc -shared -fPIC -I <vamsc>/include/vams/vpi app.c -o app.so
 *     vamsc --run design.v --vpi=./app.so
 *
 * vamsc calls every routine of the application's vlog_startup_routines array
 * (26.2.4) before it elaborates the design. Implementation: src/vpi/.
 *
 * Verilog-AMS names a few constants it gives no number to; those numbers are
 * vamsc's and sit above every Annex G number (7xx).
 */
#ifndef VPI_USER_H
#define VPI_USER_H

#include <stdarg.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- portability (Annex G) */
#ifndef PLI_TYPES
#define PLI_TYPES
typedef int32_t  PLI_INT32;
typedef uint32_t PLI_UINT32;
typedef int16_t  PLI_INT16;
typedef uint16_t PLI_UINT16;
typedef char     PLI_BYTE8;
typedef unsigned char PLI_UBYTE8;
#endif

#if defined(_WIN32)
#  ifndef PLI_DLLISPEC
#    define PLI_DLLISPEC __declspec(dllimport)
#  endif
#  ifndef PLI_DLLESPEC
#    define PLI_DLLESPEC __declspec(dllexport)
#  endif
#else
#  ifndef PLI_DLLISPEC
#    define PLI_DLLISPEC
#  endif
#  ifndef PLI_DLLESPEC
#    define PLI_DLLESPEC
#  endif
#endif
#ifndef PLI_EXTERN
#define PLI_EXTERN
#endif
#ifndef PLI_VEXTERN
#define PLI_VEXTERN extern
#endif
#ifndef PLI_PROTOTYPES
#define PLI_PROTOTYPES
#define PROTO_PARAMS(params) params
#define XXTERN PLI_EXTERN PLI_DLLISPEC
#define EETERN PLI_EXTERN PLI_DLLESPEC
#endif

typedef PLI_UINT32 *vpiHandle;

/* ---- object types (IEEE 1364-2005 26.6, Annex G) */
#define vpiAlways                    1
#define vpiAssignStmt                2
#define vpiAssignment                3
#define vpiBegin                     4
#define vpiCase                      5
#define vpiCaseItem                  6
#define vpiConstant                  7
#define vpiContAssign                8
#define vpiDeassign                  9
#define vpiDefParam                  10
#define vpiDelayControl              11
#define vpiDisable                   12
#define vpiEventControl              13
#define vpiEventStmt                 14
#define vpiFor                       15
#define vpiForce                     16
#define vpiForever                   17
#define vpiFork                      18
#define vpiFuncCall                  19
#define vpiFunction                  20
#define vpiGate                      21
#define vpiIf                        22
#define vpiIfElse                    23
#define vpiInitial                   24
#define vpiIntegerVar                25
#define vpiInterModPath              26
#define vpiIterator                  27
#define vpiIODecl                    28
#define vpiMemory                    29
#define vpiMemoryWord                30
#define vpiModPath                   31
#define vpiModule                    32
#define vpiNamedBegin                33
#define vpiNamedEvent                34
#define vpiNamedFork                 35
#define vpiNet                       36
#define vpiNetBit                    37
#define vpiNullStmt                  38
#define vpiOperation                 39
#define vpiParamAssign               40
#define vpiParameter                 41
#define vpiPartSelect                42
#define vpiPathTerm                  43
#define vpiPort                      44
#define vpiPortBit                   45
#define vpiPrimTerm                  46
#define vpiRealVar                   47
#define vpiStringVar                616   /* a variable of type string (Verilog-AMS 3.3); the number is IEEE 1800's, the LRM gives none */
#define vpiReg                       48
#define vpiRegBit                    49
#define vpiRelease                   50
#define vpiRepeat                    51
#define vpiRepeatControl             52
#define vpiSchedEvent                53
#define vpiSpecParam                 54
#define vpiSwitch                    55
#define vpiSysFuncCall               56
#define vpiSysTaskCall               57
#define vpiTableEntry                58
#define vpiTask                      59
#define vpiTaskCall                  60
#define vpiTchk                      61
#define vpiTchkTerm                  62
#define vpiTimeVar                   63
#define vpiTimeQueue                 64
#define vpiUdp                       65
#define vpiUdpDefn                   66
#define vpiUserSystf                 67
#define vpiVarSelect                 68
#define vpiWait                      69
#define vpiWhile                     70
#define vpiAttribute                 105
#define vpiBitSelect                 106
#define vpiCallback                  107
#define vpiDelayTerm                 108
#define vpiDelayDevice               109
#define vpiFrame                     110
#define vpiGateArray                 111
#define vpiModuleArray               112
#define vpiPrimitiveArray            113
#define vpiNetArray                  114
#define vpiRange                     115
#define vpiRegArray                  116
#define vpiSwitchArray               117
#define vpiUdpArray                  118
#define vpiContAssignBit             128
#define vpiNamedEventArray           129
#define vpiIndexedPartSelect         130
#define vpiGenScopeArray             133
#define vpiGenScope                  134
#define vpiGenVar                    135

/* ---- one-to-one and one-to-many relationships */
#define vpiCondition                 71
#define vpiDelay                     72
#define vpiElseStmt                  73
#define vpiForIncStmt                74
#define vpiForInitStmt               75
#define vpiHighConn                  76
#define vpiLhs                       77
#define vpiIndex                     78
#define vpiLeftRange                 79
#define vpiLowConn                   80
#define vpiParent                    81
#define vpiRhs                       82
#define vpiRightRange                83
#define vpiScope                     84
#define vpiSysTfCall                 85
#define vpiTchkDataTerm              86
#define vpiTchkNotifier              87
#define vpiTchkRefTerm               88
#define vpiArgument                  89
#define vpiBit                       90
#define vpiDriver                    91
#define vpiInternalScope             92
#define vpiLoad                      93
#define vpiModDataPathIn             94
#define vpiModPathIn                 95
#define vpiModPathOut                96
#define vpiOperand                   97
#define vpiPortInst                  98
#define vpiProcess                   99
#define vpiVariables                 100
#define vpiUse                       101
#define vpiExpr                      102
#define vpiPrimitive                 103
#define vpiStmt                      104
#define vpiActiveTimeFormat          119
#define vpiInTerm                    120
#define vpiInstanceArray             121
#define vpiLocalDriver               122
#define vpiLocalLoad                 123
#define vpiOutTerm                   124
#define vpiPorts                     125
#define vpiSimNet                    126
#define vpiTaskFunc                  127
#define vpiBaseExpr                  131
#define vpiWidthExpr                 132

/* ---- properties, each followed by the values it takes */
#define vpiUndefined                 -1
#define vpiType                      1
#define vpiName                      2
#define vpiFullName                  3
#define vpiSize                      4
#define vpiFile                      5
#define vpiLineNo                    6
#define vpiTopModule                 7
#define vpiCellInstance              8
#define vpiDefName                   9
#define vpiProtected                 10
#define vpiTimeUnit                  11
#define vpiTimePrecision             12
#define vpiDefNetType                13
#define vpiUnconnDrive               14
#define vpiHighZ                     1
#define vpiPull1                     2
#define vpiPull0                     3
#define vpiDefFile                   15
#define vpiDefLineNo                 16
#define vpiDefDelayMode              47
#define vpiDelayModeNone             1
#define vpiDelayModePath             2
#define vpiDelayModeDistrib          3
#define vpiDelayModeUnit             4
#define vpiDelayModeZero             5
#define vpiDelayModeMTM              6
#define vpiDefDecayTime              48
#define vpiScalar                    17
#define vpiVector                    18
#define vpiExplicitName              19
#define vpiDirection                 20
#define vpiInput                     1
#define vpiOutput                    2
#define vpiInout                     3
#define vpiMixedIO                   4
#define vpiNoDirection               5
#define vpiConnByName                21
#define vpiNetType                   22
#define vpiWire                      1
#define vpiWand                      2
#define vpiWor                       3
#define vpiTri                       4
#define vpiTri0                      5
#define vpiTri1                      6
#define vpiTriReg                    7
#define vpiTriAnd                    8
#define vpiTriOr                     9
#define vpiSupply1                   10
#define vpiSupply0                   11
#define vpiNone                      12
#define vpiUwire                     13
#define vpiExplicitScalared          23
#define vpiExplicitVectored          24
#define vpiExpanded                  25
#define vpiImplicitDecl              26
#define vpiChargeStrength            27
#define vpiLargeCharge               16
#define vpiMediumCharge              4
#define vpiSmallCharge               2
#define vpiArray                     28
#define vpiPortIndex                 29
#define vpiTermIndex                 30
#define vpiStrength0                 31
#define vpiStrength1                 32
#define vpiPrimType                  33
#define vpiAndPrim                   1
#define vpiNandPrim                  2
#define vpiNorPrim                   3
#define vpiOrPrim                    4
#define vpiXorPrim                   5
#define vpiXnorPrim                  6
#define vpiBufPrim                   7
#define vpiNotPrim                   8
#define vpiBufif0Prim                9
#define vpiBufif1Prim                10
#define vpiNotif0Prim                11
#define vpiNotif1Prim                12
#define vpiNmosPrim                  13
#define vpiPmosPrim                  14
#define vpiCmosPrim                  15
#define vpiRnmosPrim                 16
#define vpiRpmosPrim                 17
#define vpiRcmosPrim                 18
#define vpiRtranPrim                 19
#define vpiRtranif0Prim              20
#define vpiRtranif1Prim              21
#define vpiTranPrim                  22
#define vpiTranif0Prim               23
#define vpiTranif1Prim               24
#define vpiPullupPrim                25
#define vpiPulldownPrim              26
#define vpiSeqPrim                   27
#define vpiCombPrim                  28
#define vpiPolarity                  34
#define vpiDataPolarity              35
#define vpiPositive                  1
#define vpiNegative                  2
#define vpiUnknown                   3
#define vpiEdge                      36
#define vpiNoEdge                    0
#define vpiEdge01                    1
#define vpiEdge10                    2
#define vpiEdge0x                    4
#define vpiEdgex1                    8
#define vpiEdge1x                    16
#define vpiEdgex0                    32
#define vpiPosedge                   (vpiEdgex1 | vpiEdge01 | vpiEdge0x)
#define vpiNegedge                   (vpiEdgex0 | vpiEdge10 | vpiEdge1x)
#define vpiAnyEdge                   (vpiPosedge | vpiNegedge)
#define vpiPathType                  37
#define vpiPathFull                  1
#define vpiPathParallel              2
#define vpiTchkType                  38
#define vpiSetup                     1
#define vpiHold                      2
#define vpiPeriod                    3
#define vpiWidth                     4
#define vpiSkew                      5
#define vpiRecovery                  6
#define vpiNoChange                  7
#define vpiSetupHold                 8
#define vpiFullskew                  9
#define vpiRecrem                    10
#define vpiRemoval                   11
#define vpiTimeskew                  12
#define vpiOpType                    39
#define vpiMinusOp                   1
#define vpiPlusOp                    2
#define vpiNotOp                     3
#define vpiBitNegOp                  4
#define vpiUnaryAndOp                5
#define vpiUnaryNandOp               6
#define vpiUnaryOrOp                 7
#define vpiUnaryNorOp                8
#define vpiUnaryXorOp                9
#define vpiUnaryXNorOp               10
#define vpiSubOp                     11
#define vpiDivOp                     12
#define vpiModOp                     13
#define vpiEqOp                      14
#define vpiNeqOp                     15
#define vpiCaseEqOp                  16
#define vpiCaseNeqOp                 17
#define vpiGtOp                      18
#define vpiGeOp                      19
#define vpiLtOp                      20
#define vpiLeOp                      21
#define vpiLShiftOp                  22
#define vpiRShiftOp                  23
#define vpiAddOp                     24
#define vpiMultOp                    25
#define vpiLogAndOp                  26
#define vpiLogOrOp                   27
#define vpiBitAndOp                  28
#define vpiBitOrOp                   29
#define vpiBitXorOp                  30
#define vpiBitXNorOp                 31
#define vpiBitXnorOp                 31
#define vpiConditionOp               32
#define vpiConcatOp                  33
#define vpiMultiConcatOp             34
#define vpiEventOrOp                 35
#define vpiNullOp                    36
#define vpiListOp                    37
#define vpiMinTypMaxOp               38
#define vpiPosedgeOp                 39
#define vpiNegedgeOp                 40
#define vpiArithLShiftOp             41
#define vpiArithRShiftOp             42
#define vpiPowerOp                   43
#define vpiConstType                 40
#define vpiDecConst                  1
#define vpiRealConst                 2
#define vpiBinaryConst               3
#define vpiOctConst                  4
#define vpiHexConst                  5
#define vpiStringConst               6
#define vpiIntConst                  7
#define vpiTimeConst                 8
#define vpiBlocking                  41
#define vpiCaseType                  42
#define vpiCaseExact                 1
#define vpiCaseX                     2
#define vpiCaseZ                     3
#define vpiNetDeclAssign             43
#define vpiFuncType                  44
#define vpiIntFunc                   1
#define vpiRealFunc                  2
#define vpiTimeFunc                  3
#define vpiSizedFunc                 4
#define vpiSizedSignedFunc           5
#define vpiSysFuncType               44
#define vpiSysFuncInt                vpiIntFunc
#define vpiSysFuncReal               vpiRealFunc
#define vpiSysFuncTime               vpiTimeFunc
#define vpiSysFuncSized              vpiSizedFunc
#define vpiUserDefn                  45
#define vpiScheduled                 46
#define vpiActive                    49
#define vpiAutomatic                 50
#define vpiCell                      51
#define vpiConfig                    52
#define vpiConstantSelect            53
#define vpiDecompile                 54
#define vpiDefAttribute              55
#define vpiDelayType                 56
#define vpiModPathDelay              1
#define vpiInterModPathDelay         2
#define vpiMIPDelay                  3
#define vpiIteratorType              57
#define vpiLibrary                   58
#define vpiMultiArray                59
#define vpiOffset                    60
#define vpiResolvedNetType           61
#define vpiSaveRestartID             62
#define vpiSaveRestartLocation       63
#define vpiValid                     64
#define vpiValidFalse                0
#define vpiValidTrue                 1
#define vpiSigned                    65
#define vpiLocalParam                70
#define vpiModPathHasIfNone          71
#define vpiIndexedPartSelectType     72
#define vpiPosIndexed                1
#define vpiNegIndexed                2
#define vpiIsMemory                  73

/* ---- vpi_control() operations (27.5) */
#define vpiStop                      66
#define vpiFinish                    67
#define vpiReset                     68
#define vpiSetInteractiveScope       69

/* ---- time types (s_vpi_time.type) */
#define vpiScaledRealTime            1
#define vpiSimTime                   2
#define vpiSuppressTime              3

/* ---- strengths (s_vpi_strengthval) */
#define vpiSupplyDrive               128
#define vpiStrongDrive               64
#define vpiPullDrive                 32
#define vpiWeakDrive                 8
#define vpiHiZ                       1

/* ---- value formats (s_vpi_value.format) */
#define vpiBinStrVal                 1
#define vpiOctStrVal                 2
#define vpiDecStrVal                 3
#define vpiHexStrVal                 4
#define vpiScalarVal                 5
#define vpiIntVal                    6
#define vpiRealVal                   7
#define vpiStringVal                 8
#define vpiVectorVal                 9
#define vpiStrengthVal               10
#define vpiTimeVal                   11
#define vpiObjTypeVal                12
#define vpiSuppressVal               13

/* ---- vpi_put_value() flags */
#define vpiNoDelay                   1
#define vpiInertialDelay             2
#define vpiTransportDelay            3
#define vpiPureTransportDelay        4
#define vpiForceFlag                 5
#define vpiReleaseFlag               6
#define vpiCancelEvent               7
#define vpiReturnEvent               4096

/* ---- scalar values */
#define vpi0                         0
#define vpi1                         1
#define vpiZ                         2
#define vpiX                         3
#define vpiH                         4
#define vpiL                         5
#define vpiDontCare                  6

/* ---- s_vpi_systf_data.type */
#define vpiSysTask                   1
#define vpiSysFunc                   2

/* ---- error states and levels (vpi_chk_error) */
#define vpiCompile                   1
#define vpiPLI                       2
#define vpiRun                       3
#define vpiNotice                    1
#define vpiWarning                   2
#define vpiError                     3
#define vpiSystem                    4
#define vpiInternal                  5

/* ---- callback reasons (s_cb_data.reason) */
#define cbValueChange                1
#define cbStmt                       2
#define cbForce                      3
#define cbRelease                    4
#define cbAtStartOfSimTime           5
#define cbReadWriteSynch             6
#define cbReadOnlySynch              7
#define cbNextSimTime                8
#define cbAfterDelay                 9
#define cbEndOfCompile               10
#define cbStartOfSimulation          11
#define cbEndOfSimulation            12
#define cbError                      13
#define cbTchkViolation              14
#define cbStartOfSave                15
#define cbEndOfSave                  16
#define cbStartOfRestart             17
#define cbEndOfRestart               18
#define cbStartOfReset               19
#define cbEndOfReset                 20
#define cbEnterInteractive           21
#define cbExitInteractive            22
#define cbInteractiveScopeChange     23
#define cbUnresolvedSystf            24
#define cbAssign                     25
#define cbDeassign                   26
#define cbDisable                    27
#define cbPLIError                   28
#define cbSignal                     29
/* 27.33.2 describes these two; Annex G gives them no number: IEEE 1800's. */
#define cbNBASynch                   30
#define cbAtEndOfSimTime             31

/* ---- Verilog-AMS (LRM 2023 clauses 11 and 12): numbers chosen by vamsc */
#define vpiAnalogTime                4     /* s_vpi_time.type: the analog time in seconds, in `real` (12.15) */
#define vpiExpStrVal                 710   /* s_vpi_analog_value.format (12.10) */
#define vpiQuantity                  720   /* 11.6.7 */
#define vpiBranch                    721   /* 11.6.6 */
#define vpiBranchObj                 721
#define vpiPotential                 722
#define vpiFlow                      723
#define vpiPosNode                   724
#define vpiNegNode                   725
#define vpiNode                      726   /* 11.6.5 */
#define vpiDiscipline                727
#define vpiNature                    728
#define vpiFlowNature                729
#define vpiPotentialNature           731
#define vpiChild                     732
#define vpiAnalog                    733   /* 11.6.21 the analog process */
#define vpiContrib                   734   /* 11.6.20 a contribution */
#define vpiDirect                    735   /* bool: `<+` rather than an indirect contribution */
#define vpiAccessFunc                736   /* 11.6.19 */
#define vpiSource                    737   /* 11.6.7 bool: something contributes to the quantity */
#define vpiEquationTarget            738   /* 11.6.7 bool: the target of an indirect contribution */
#define vpiDomain                    739   /* 11.6.8, 11.6.10 int: one of the next two */
#define vpiContinuous                747
#define vpiDiscrete                  748
#define vpiDerivative                730   /* vpi_handle_multi(vpiDerivative, ...) (12.22.1) */
#define vpiAnalogSysTask             740   /* s_vpi_analog_systf_data.type (12.32) */
#define vpiSysAnalogTask             740
#define vpiAnalogSysFunc             741
#define vpiAnalogSysFunction         741
#define vpiSysFunction               vpiSysFunc
#define vpiStartTime                 742   /* vpi_get_real(prop, NULL) (12.18) */
#define vpiEndTime                   743
#define vpiTransientMaxStep          744
#define vpiStartFrequency            745
#define vpiEndFrequency              746
#define vpiRejectTransientStep       730   /* vpi_control() of an analog run */
#define vpiTransientFailConverge     731
#define vpiIsProtected               vpiProtected

/* 12.31.3 analog callback reasons */
#define acbInitialStep               701
#define acbFinalStep                 702
#define acbAbsTime                   703
#define acbElapsedTime               704
#define acbConvergenceTest           705
#define acbAcceptedPoint             706

/* ---- structures */
typedef struct t_vpi_time {
  PLI_INT32  type;             /* vpiScaledRealTime, vpiSimTime, vpiSuppressTime, vpiAnalogTime */
  PLI_UINT32 high, low;        /* vpiSimTime: the 64-bit time in simulation time units */
  double     real;             /* vpiScaledRealTime, vpiAnalogTime */
} s_vpi_time, *p_vpi_time;

typedef struct t_vpi_delay {
  struct t_vpi_time *da;       /* the delays, allocated by the application */
  PLI_INT32 no_of_delays;
  PLI_INT32 time_type;         /* vpiScaledRealTime, vpiSimTime, vpiSuppressTime */
  PLI_INT32 mtm_flag;          /* min:typ:max triples */
  PLI_INT32 append_flag;       /* vpi_put_delays: add to the delays there */
  PLI_INT32 pulsere_flag;      /* pulse reject and error limits follow each delay */
} s_vpi_delay, *p_vpi_delay;

#ifndef VPI_VECVAL
#define VPI_VECVAL
typedef struct t_vpi_vecval {  /* 32 bits: ab 00 = 0, 10 = 1, 11 = x, 01 = z */
  PLI_INT32 aval, bval;
} s_vpi_vecval, *p_vpi_vecval;
#endif

typedef struct t_vpi_strengthval {
  PLI_INT32 logic;             /* vpi0, vpi1, vpiX, vpiZ */
  PLI_INT32 s0, s1;            /* strengths of the 0 and 1 parts */
} s_vpi_strengthval, *p_vpi_strengthval;

typedef struct t_vpi_value {
  PLI_INT32 format;            /* vpiBinStrVal ... vpiSuppressVal */
  union {
    PLI_BYTE8 *str;
    PLI_INT32 scalar;
    PLI_INT32 integer;
    double real;
    struct t_vpi_time *time;
    struct t_vpi_vecval *vector;
    struct t_vpi_strengthval *strength;
    PLI_BYTE8 *misc;
  } value;
} s_vpi_value, *p_vpi_value;

typedef struct t_vpi_systf_data {
  PLI_INT32 type;              /* vpiSysTask, vpiSysFunc */
  PLI_INT32 sysfunctype;       /* vpiIntFunc, vpiRealFunc, vpiTimeFunc, vpiSizedFunc, vpiSizedSignedFunc */
  PLI_BYTE8 *tfname;           /* begins with `$` */
  PLI_INT32 (*calltf)(PLI_BYTE8 *);
  PLI_INT32 (*compiletf)(PLI_BYTE8 *);
  PLI_INT32 (*sizetf)(PLI_BYTE8 *);
  PLI_BYTE8 *user_data;
} s_vpi_systf_data, *p_vpi_systf_data;

typedef struct t_vpi_vlog_info {
  PLI_INT32 argc;
  PLI_BYTE8 **argv;
  PLI_BYTE8 *product;
  PLI_BYTE8 *version;
} s_vpi_vlog_info, *p_vpi_vlog_info;

typedef struct t_vpi_error_info {
  PLI_INT32 state;             /* vpiCompile, vpiPLI, vpiRun */
  PLI_INT32 level;             /* vpiNotice ... vpiInternal */
  PLI_BYTE8 *message;
  PLI_BYTE8 *product;
  PLI_BYTE8 *code;
  PLI_BYTE8 *file;
  PLI_INT32 line;
} s_vpi_error_info, *p_vpi_error_info;

typedef struct t_cb_data {
  PLI_INT32 reason;            /* cbValueChange ..., acbInitialStep ... */
  PLI_INT32 (*cb_rtn)(struct t_cb_data *);
  vpiHandle obj;
  p_vpi_time time;
  p_vpi_value value;
  PLI_INT32 index;             /* the bit or element that changed */
  PLI_BYTE8 *user_data;
} s_cb_data, *p_cb_data;

/* Verilog-AMS 12.10: an analog value, real and imaginary parts. */
typedef struct t_vpi_analog_value {
  PLI_INT32 format;            /* vpiRealVal, vpiExpStrVal, vpiDecStrVal, vpiStringVal */
  union { PLI_BYTE8 *str; double real; PLI_BYTE8 *misc; } real;
  union { PLI_BYTE8 *str; double real; PLI_BYTE8 *misc; } imaginary;
} s_vpi_analog_value, *p_vpi_analog_value;

/* Verilog-AMS 12.32.2: the partial derivatives a derivtf declares. 12.22.2 calls the
 * third member derivative_to; both names reach it. */
typedef struct t_vpi_stf_partials {
  PLI_INT32 count;
  PLI_INT32 *derivative_of;    /* 0 = the returned value, 1 = the first argument, ... */
  union {
    PLI_INT32 *derivative_wrt; /* 1 = the first argument, ... */
    PLI_INT32 *derivative_to;
  };
} t_vpi_stf_partials, s_vpi_stf_partials, *p_vpi_stf_partials;

/* Verilog-AMS 12.32.1 (Figure 12-18): an analog system task or function. */
typedef struct t_vpi_analog_systf_data {
  PLI_INT32 type;              /* vpiAnalogSysTask, vpiAnalogSysFunc */
  PLI_INT32 sysfunctype;       /* vpiIntFunc, vpiRealFunc */
  PLI_BYTE8 *tfname;
  PLI_INT32 (*calltf)(struct t_cb_data *);
  PLI_INT32 (*compiletf)(struct t_cb_data *);
  PLI_INT32 (*sizetf)(struct t_cb_data *);
  p_vpi_stf_partials (*derivtf)(struct t_cb_data *);
  PLI_BYTE8 *user_data;
} s_vpi_analog_systf_data, *p_vpi_analog_systf_data;

/* ---- routines (IEEE 1364-2005 clause 27, Verilog-AMS clause 12) */
XXTERN vpiHandle  vpi_register_cb PROTO_PARAMS((p_cb_data cb_data_p));
XXTERN PLI_INT32  vpi_remove_cb PROTO_PARAMS((vpiHandle cb_obj));
XXTERN void       vpi_get_cb_info PROTO_PARAMS((vpiHandle object, p_cb_data cb_data_p));
XXTERN vpiHandle  vpi_register_systf PROTO_PARAMS((p_vpi_systf_data systf_data_p));
XXTERN void       vpi_get_systf_info PROTO_PARAMS((vpiHandle object, p_vpi_systf_data systf_data_p));
XXTERN vpiHandle  vpi_register_analog_systf PROTO_PARAMS((p_vpi_analog_systf_data systf_data_p));
XXTERN void       vpi_get_analog_systf_info PROTO_PARAMS((vpiHandle object, p_vpi_analog_systf_data systf_data_p));
XXTERN vpiHandle  vpi_handle_by_name PROTO_PARAMS((PLI_BYTE8 *name, vpiHandle scope));
XXTERN vpiHandle  vpi_handle_by_index PROTO_PARAMS((vpiHandle object, PLI_INT32 indx));
XXTERN vpiHandle  vpi_handle_by_multi_index PROTO_PARAMS((vpiHandle obj, PLI_INT32 num_index, PLI_INT32 *index_array));
XXTERN vpiHandle  vpi_handle PROTO_PARAMS((PLI_INT32 type, vpiHandle refHandle));
XXTERN vpiHandle  vpi_handle_multi PROTO_PARAMS((PLI_INT32 type, vpiHandle refHandle1, vpiHandle refHandle2, ...));
XXTERN vpiHandle  vpi_iterate PROTO_PARAMS((PLI_INT32 type, vpiHandle refHandle));
XXTERN vpiHandle  vpi_scan PROTO_PARAMS((vpiHandle iterator));
XXTERN PLI_INT32  vpi_get PROTO_PARAMS((PLI_INT32 property, vpiHandle object));
XXTERN PLI_BYTE8 *vpi_get_str PROTO_PARAMS((PLI_INT32 property, vpiHandle object));
XXTERN double     vpi_get_real PROTO_PARAMS((PLI_INT32 property, vpiHandle object));
XXTERN void       vpi_get_delays PROTO_PARAMS((vpiHandle object, p_vpi_delay delay_p));
XXTERN void       vpi_put_delays PROTO_PARAMS((vpiHandle object, p_vpi_delay delay_p));
XXTERN void       vpi_get_value PROTO_PARAMS((vpiHandle expr, p_vpi_value value_p));
XXTERN vpiHandle  vpi_put_value PROTO_PARAMS((vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags));
XXTERN void       vpi_get_analog_value PROTO_PARAMS((vpiHandle object, p_vpi_analog_value value_p));
XXTERN void       vpi_get_time PROTO_PARAMS((vpiHandle object, p_vpi_time time_p));
XXTERN double     vpi_get_analog_time PROTO_PARAMS((void));
XXTERN double     vpi_get_analog_delta PROTO_PARAMS((void));
XXTERN double     vpi_get_analog_freq PROTO_PARAMS((void));
XXTERN PLI_UINT32 vpi_mcd_open PROTO_PARAMS((PLI_BYTE8 *fileName));
XXTERN PLI_UINT32 vpi_mcd_close PROTO_PARAMS((PLI_UINT32 mcd));
XXTERN PLI_BYTE8 *vpi_mcd_name PROTO_PARAMS((PLI_UINT32 cd));
XXTERN PLI_INT32  vpi_mcd_printf PROTO_PARAMS((PLI_UINT32 mcd, PLI_BYTE8 *format, ...));
XXTERN PLI_INT32  vpi_printf PROTO_PARAMS((const PLI_BYTE8 *format, ...));
XXTERN PLI_INT32  vpi_compare_objects PROTO_PARAMS((vpiHandle object1, vpiHandle object2));
XXTERN PLI_INT32  vpi_chk_error PROTO_PARAMS((p_vpi_error_info error_info_p));
XXTERN PLI_INT32  vpi_free_object PROTO_PARAMS((vpiHandle object));
XXTERN PLI_INT32  vpi_release_handle PROTO_PARAMS((vpiHandle object));
XXTERN PLI_INT32  vpi_get_vlog_info PROTO_PARAMS((p_vpi_vlog_info vlog_info_p));
XXTERN PLI_INT32  vpi_put_data PROTO_PARAMS((PLI_INT32 id, PLI_BYTE8 *dataLoc, PLI_INT32 numOfBytes));
XXTERN PLI_INT32  vpi_get_data PROTO_PARAMS((PLI_INT32 id, PLI_BYTE8 *dataLoc, PLI_INT32 numOfBytes));
XXTERN void      *vpi_get_userdata PROTO_PARAMS((vpiHandle obj));
XXTERN PLI_INT32  vpi_put_userdata PROTO_PARAMS((vpiHandle obj, void *userdata));
XXTERN PLI_INT32  vpi_vprintf PROTO_PARAMS((PLI_BYTE8 *format, va_list ap));
XXTERN PLI_INT32  vpi_mcd_vprintf PROTO_PARAMS((PLI_UINT32 mcd, PLI_BYTE8 *format, va_list ap));
XXTERN PLI_INT32  vpi_flush PROTO_PARAMS((void));
XXTERN PLI_INT32  vpi_mcd_flush PROTO_PARAMS((PLI_UINT32 mcd));
XXTERN PLI_INT32  vpi_control PROTO_PARAMS((PLI_INT32 operation, ...));
/* Verilog-AMS 12.36: the same routine under its Verilog-AMS name */
XXTERN PLI_INT32  vpi_sim_control PROTO_PARAMS((PLI_INT32 operation, ...));

#ifdef __cplusplus
}
#endif

#endif /* VPI_USER_H */
