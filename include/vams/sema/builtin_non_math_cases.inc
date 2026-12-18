// `case` labels of every built-in whose class is not Math, for the switches that give code
// to the Math built-ins only (value, derivative, machine code). Used as
//
//     switch (b) {
//       case Builtin::Sin: ...          every Math row: forced by -Werror=switch
//     #include "vams/sema/builtin_non_math_cases.inc"
//         return ...;                   what the switch yields for everything else
//     }
//
// so a new Math row still stops the build at each such switch, and a row of another
// class (an operator or system function the reference interpreter executes) does not.
#define VAMS_BUILTIN_CASE_Math(name)
#define VAMS_BUILTIN_CASE_MathN(name) case Builtin::name:
#define VAMS_BUILTIN_CASE_AnalogOp(name) case Builtin::name:
#define VAMS_BUILTIN_CASE_SysFunc(name) case Builtin::name:
#define VAMS_BUILTIN_CASE_Event(name) case Builtin::name:
#define VAMS_BUILTIN_CASE_Noise(name) case Builtin::name:
#define VAMS_BUILTIN_CASE_Impure(name) case Builtin::name:
#define BUILTIN(name, spelling, minArgs, maxArgs, cls, langs) VAMS_BUILTIN_CASE_##cls(name)
#include "vams/defs/builtins.def"
#undef VAMS_BUILTIN_CASE_Math
#undef VAMS_BUILTIN_CASE_MathN
#undef VAMS_BUILTIN_CASE_AnalogOp
#undef VAMS_BUILTIN_CASE_SysFunc
#undef VAMS_BUILTIN_CASE_Event
#undef VAMS_BUILTIN_CASE_Noise
#undef VAMS_BUILTIN_CASE_Impure
case Builtin::Count_:
