#ifndef ELVM_H
#define ELVM_H

#include "lexer.h"

// Number of variable slots the VM allocates, both for globals and for each
// call frame's locals. Set once, right before VMRun(), to the peak number of
// variables simultaneously in scope anywhere in the compiled program -- so
// there's no fixed cap on how many variables a program can declare.
extern int variableSlotCount;

// Default max characters per string when no explicit str[size] is given.
// A custom size is not limited by this -- see AllocateStringStorage.
#define MAX_STR_LEN 256

// Kept only for the small handful of fixed-size name buffers (variable and
// function names, unrelated to string content length).
#define INSTRUCTION_MAX_LEN 256

// Max depth of function call nesting (including recursion), guards against
// runaway/infinite recursion with a clean error instead of a native crash.
#define MAX_CALL_DEPTH 500

// VM instruction types
typedef enum {
  OP_PRINT,
  OP_PRINT_VALUE,
  OP_PRINT_STR_VAR,
  OP_HALT,
  OP_DECLARE_INT,
  OP_DECLARE_FLOAT,
  OP_DECLARE_BOOL,
  OP_DECLARE_STR,
  OP_STORE_VAR,
  OP_STORE_STR,
  OP_PUSH_NUMBER,
  OP_PUSH_VAR,
  OP_PUSH_ARR,
  OP_STORE_ARR,
  OP_BROADCAST_ARR,
  OP_BROADCAST_STR_ARR,
  OP_ADD,
  OP_SUB,
  OP_MUL,
  OP_DIV,
  OP_IDIV,
  OP_CMP_GT,
  OP_CMP_LT,
  OP_CMP_EQ,
  OP_CMP_GE,
  OP_CMP_LE,
  OP_CMP_NE,
  OP_AND,
  OP_OR,
  OP_NOT,
  OP_JUMP,
  OP_JUMP_IF_FALSE,
  OP_POP,
  OP_PUSH_LAST_NONE_FLAG,
  OP_STR_IS_NONE,
  OP_STR_IS_NOT_NONE,
  OP_CMP_STR_EQ,
  OP_CMP_STR_NE,
  OP_STR_VALUE_IS_NONE,
  OP_STR_VALUE_IS_NOT_NONE,
  OP_CALL,
  OP_RETURN,
  OP_PUSH_STRING_VALUE,
  OP_POP_STRING_VALUE,
  OP_PRINT_STRING_VALUE,
  OP_INPUT_STR,
  OP_DUP,
  // Duplicate the numeric array-argument value beneath its staged NONE flag.
  OP_DUP_ARRAY_ARG_VALUE,
  OP_DUP_STRING_VALUE,
  OP_PUSH_ARR_ELEMENT_TO_STAGE,
  OP_PUSH_STR_ARR_ELEMENT_TO_STAGE,
  OP_RETURN_ARR,
  OP_RETURN_STR_ARR,
  OP_CAPTURE_RETURNED_ARR,
  OP_CAPTURE_RETURNED_STR_ARR,
  OP_INDEX_RETURNED_ARR,
  OP_INDEX_RETURNED_STR_ARR,
  OP_DISCARD_RETURNED_ARR,
  
  // format() / print "..", args / input "..", args -- see the fields below
  // format() / print "..", args / input "..", args / other builtin function
  // calls (see OP_CALL_BUILTIN below) -- OP_FORMAT_ARG_BEGIN/OP_FORMAT_ARG
  // collect a call's arguments (with their types) in order, onto a stack
  // that supports nesting; OP_FORMAT_STRING or OP_CALL_BUILTIN then consumes
  // the top (innermost) argument list to produce a result.
  OP_FORMAT_ARG_BEGIN,
  OP_FORMAT_ARG,
  OP_FORMAT_STRING,
  OP_SCAN_STRING,
  
  // Built-in functions (int(), float(), str(), len(), abs(), min(), max(),
  // pow(), sqrt(), round(), floor(), ceil(), upper(), lower(), trim(),
  // random()) -- see BuiltinId in elvm.c. Arguments are pushed the same way
  // a user function call's arguments are (numeric stack or string stack,
  // depending on type), then this single instruction pops them, runs the
  // native implementation, and pushes the result.
  OP_CALL_BUILTIN,
  
  // sscanf(source, "<fmt>", var1, var2, ...) -- like OP_SCAN_STRING, but the
  // text to parse is a string value/expression instead of a line read from
  // stdin.
  OP_SSCANF,
  
  // split(source, var1, var2, ...) -- splits 'source' on whitespace into
  // var1, var2, ... (always strings), the same tokenizing OP_SCAN_STRING and
  // OP_SSCANF use, just with no format string of its own.
  OP_SPLIT,
  
  // Call a native function from a plugin (see plugin.h). Arguments are
  // collected the same way OP_CALL_BUILTIN's are (OP_FORMAT_ARG_BEGIN, one
  // OP_FORMAT_ARG per argument), 'nativeIndex' says which native to run, and
  // its result (if it has one) is pushed like a user function's return value.
  OP_CALL_NATIVE,
  
  // Dictionaries (the 'dict' type, see dict.h). The dictionary an instruction
  // works on is variable 'varIndex' (+ the element index popped from the
  // numeric stack when 'destIsArray' is set, for an array of dictionaries).
  // The key is 'stringLiteral' when it was written as a literal, or the top
  // of the string-value stack when 'keyFromStack' is set.
  
  // Make the dictionary (or array of dictionaries) of a 'var dict' declaration
  OP_DECLARE_DICT,
  
  // dict["key"] = value: pops the number (valueType says int or float) off
  // the numeric stack, or the text off the string-value stack
  OP_DICT_SET_NUM,
  OP_DICT_SET_STR,
  
  // dict["key"] used as a value: pushes the number onto the numeric stack, or
  // the text onto the string-value stack. 'valueType' is the type the value
  // has to be (VAR_FLOAT for any number, VAR_INT when it has to be a whole
  // number, VAR_STR), a different type stored there is a runtime error.
  OP_DICT_GET_NUM,
  OP_DICT_GET_STR,
  
  // dict["key"] += / -= number: the key must already hold a number. 'dictOp'
  // is 0 for + and 1 for -, 'valueType' is the type of the number popped off
  // the numeric stack (the result stays an int only if both sides are ints).
  OP_DICT_UPDATE,
  
  // print dict["key"]; and a dict["key"] argument of format() / print: the
  // value is printed (or collected) as whatever type it holds.
  OP_DICT_PRINT_VALUE,
  OP_DICT_FORMAT_ARG,
  
  // print dict; writes the whole dictionary, like {"a": 1, "b": "text"}
  OP_DICT_PRINT_ALL,
  
  // A whole dictionary as the argument of a built-in function (len, has_key,
  // key_at, remove_key): adds it to the argument list being collected.
  OP_DICT_REF_ARG,
  
  // dict["a"] = other["b"] and dict["a"] == other["b"], where neither side's
  // type is known before the program runs: OP_DICT_GET_DYN reads an entry
  // (int, float or str) onto its own stack, OP_DICT_SET_DYN stores the top of
  // that stack in an entry, and OP_DICT_CMP compares the top two ('dictOp' is
  // 0 for ==, 1 !=, 2 >, 3 <, 4 >=, 5 <=) and pushes the bool result.
  OP_DICT_GET_DYN,
  OP_DICT_SET_DYN,
  OP_DICT_CMP,
  
  // Dictionary references. Instead of naming a variable, a dictionary
  // instruction can take its dictionary from the dictionary reference stack
  // ('viaRef'; the reference is popped unless 'keepRef' is set). This is how
  // a dictionary inside another one (dict["a"]["b"]), a whole-dictionary
  // argument and a temporary dictionary are reached.
  
  // Push a reference to a dictionary variable (or one element of an array of
  // dictionaries: the index is popped off the numeric stack)
  OP_DICT_REF_VAR,
  
  // Pop a reference, push a reference to the dictionary that is stored under
  // the key (the entry has to hold a dictionary)
  OP_DICT_REF_CHILD,
  
  // Push a reference to a new empty dictionary that nobody else owns. It is
  // freed when the reference is popped and not given to something else.
  OP_DICT_REF_NEW,
  
  // Pop a reference (and free the dictionary if it is a temporary one)
  OP_DICT_REF_POP,
  
  // dest = source: pops the source reference, then the destination reference
  OP_DICT_COPY,
  
  // Remove every key of the dictionary
  OP_DICT_CLEAR,
  
  // dict["key"] = {} : the key now holds a new empty dictionary
  OP_DICT_SET_NEWDICT,
  
  // dict["key"] = NONE
  OP_DICT_SET_NONE,
  
  // Pushes true if the entry holds NONE ('dictOp' 0) or if it does not
  // ('dictOp' 1)
  OP_DICT_IS_NONE,
  
  // Pops a number that came out of dictionary math and checks that it is a
  // whole number inside the int range, then pushes it again. The result is
  // used where an int is needed.
  OP_NUM_TO_INT_CHECKED,
  
  // dict["key"] = another dictionary: pops a reference to the source
  // dictionary and stores a copy of it under the key (a temporary dictionary
  // is moved in instead of copied)
  OP_DICT_SET_COPY,
  
  // len(dict["key"]): the length of the text the entry holds, or the number of
  // keys if it holds a dictionary
  OP_DICT_LEN_ENTRY,
  
  // Turn the reference on top of the reference stack into one for a new
  // temporary dictionary that holds a copy (nothing happens if it already is
  // a temporary one). A dictionary given to a function, or returned from it,
  // is passed this way: by value, like an array.
  OP_DICT_REF_CLONE,

  // Fused hot-path opcodes (peephole-optimized)
  OP_ADD_CONST_SCALAR,
  OP_SUB_CONST_SCALAR,
  OP_JMP_IF_VAR_LT_CONST,
  OP_JMP_IF_VAR_LE_CONST,
  OP_JMP_IF_VAR_GT_CONST,
  OP_JMP_IF_VAR_GE_CONST,
  OP_JMP_IF_VAR_EQ_CONST,
  OP_JMP_IF_VAR_NE_CONST
} Opcode;

// Which native implementation OP_CALL_BUILTIN should run. len() only
// appears here for a str argument -- len() on an array is resolved entirely
// at compile time (the array's size is already known then), so it never
// reaches this list.
typedef enum {
  BUILTIN_INT,
  BUILTIN_FLOAT,
  BUILTIN_STR,
  BUILTIN_LEN,
  BUILTIN_ABS,
  BUILTIN_MIN,
  BUILTIN_MAX,
  BUILTIN_POW,
  BUILTIN_SQRT,
  BUILTIN_ROUND,
  BUILTIN_FLOOR,
  BUILTIN_CEIL,
  BUILTIN_UPPER,
  BUILTIN_LOWER,
  BUILTIN_TRIM,
  BUILTIN_RANDOM,
  BUILTIN_SLEEP,
  
  // Dictionary built-ins: len(dict) is BUILTIN_DICT_LEN
  BUILTIN_DICT_LEN,
  BUILTIN_HAS_KEY,
  BUILTIN_KEY_AT,
  BUILTIN_REMOVE_KEY
} BuiltinId;

// Supported variable types
typedef enum {
  VAR_INT,
  VAR_FLOAT,
  VAR_STR,
  VAR_BOOL,
  
  // A dictionary (see dict.h). Also used as the type of a value that is only
  // known when the program runs, like a dictionary entry given to format().
  VAR_DICT,
  
  // Only used for a dictionary entry that holds NONE (see dict.h)
  VAR_NONE
} VarType;

// Single variable entry. A scalar is simply an array with arraySize == 1,
// always stored / accessed at index 0. Storage is allocated at declare time,
// sized exactly to arraySize, so array size is only limited by available memory.
typedef struct {
  char name[TOKEN_MAX_LEN];
  
  VarType type;
  
  int isArray;
  
  // Number of elements (1 for a scalar)
  int arraySize;
  
  // Max characters allowed per string element, only used when type is VAR_STR
  int strSize;
  
  // Holds int, float, or bool values (bool as 0/1). Allocated to arraySize elements.
  double* numbers;
  
  // Holds string values, only used when type is VAR_STR. Allocated to arraySize
  // pointers, each pointing to a buffer of strSize + 1 characters.
  char** strings;
  
  // 1 if this element (or index 0 for a scalar) has never been given a real
  // value, or was explicitly set to NONE. Not used for VAR_BOOL. Allocated to
  // arraySize elements.
  int* isNone;
  
  // Holds dictionaries, only used when type is VAR_DICT. Allocated to
  // arraySize pointers, each one to a dictionary (see dict.h).
  struct Dict** dicts;
} Variable;

// Single bytecode instruction
typedef struct {
  Opcode opcode;
  
  // Variable name (OP_DECLARE_*) or literal text to print (OP_PRINT).
  // Heap-allocated, no length limit.
  char* text;
  
  // String literal to store, used by OP_DECLARE_STR and OP_STORE_STR.
  // Heap-allocated, no length limit.
  char* stringLiteral;
  
  // Numeric literal value, used by OP_PUSH_NUMBER
  double numberValue;
  
  // Destination variable slot
  int varIndex;
  
  // Source variable slot for string copy, used by OP_DECLARE_STR / OP_STORE_STR, -1 if unused
  int srcVarIndex;
  
  // Expression result type, used by OP_PRINT_VALUE to format output
  VarType valueType;
  
  // Source line, used to report runtime errors (division, array bounds)
  int line;
  
  // Bytecode index to jump to, used by OP_JUMP and OP_JUMP_IF_FALSE
  int jumpTarget;
  
  // Declares an array instead of a scalar, used by OP_DECLARE_*
  int isArray;
  
  // Number of elements to declare, used by OP_DECLARE_* when isArray is set
  int arraySize;
  
  // Max characters per string element, used by OP_DECLARE_STR (0 = use default)
  int strSize;
  
  // Destination (varIndex) is accessed by index popped from the stack,
  // used by OP_STORE_STR and OP_PRINT_STR_VAR
  int destIsArray;
  
  // Source (srcVarIndex) is accessed by index popped from the stack,
  // used by OP_DECLARE_STR and OP_STORE_STR
  int srcIsArray;
  
  // Set the destination to NONE instead of storing a value, used by
  // OP_DECLARE_INT/FLOAT/STR and OP_STORE_VAR/STORE_ARR/STORE_STR
  int storeNone;
  
  // After a normal store, also copy the NONE status of the variable that was
  // just read by the immediately preceding OP_PUSH_VAR/OP_PUSH_ARR, used by
  // OP_STORE_VAR/STORE_ARR for bare "x = y;" style assignments
  int propagateNone;
  
  // varIndex refers to a function-local slot (current call frame) instead of
  // a global variable. Used by every opcode that touches a variable.
  int isLocal;
  
  // srcVarIndex refers to a function-local slot instead of a global variable.
  // Used by OP_DECLARE_STR / OP_STORE_STR / OP_BROADCAST_STR_ARR.
  int srcIsLocal;
  
  // Instead of using stringLiteral/srcVarIndex, pop the string value straight
  // off the string-value stack. Used by OP_DECLARE_STR / OP_STORE_STR to bind
  // a string parameter, or to receive a function call's string return value.
  int sourceFromArgStack;
  
  // Instead of using stringLiteral/srcVarIndex/sourceFromArgStack, index
  // straight into the array sitting on top of returnedArrStack (the index
  // itself is already on the eval stack). Used when a call to an
  // array-returning function is indexed directly, e.g. "s = buildArr()[0];".
  int sourceFromReturnedArrIndex;
  
  // Array parameter binding mode, used by OP_DECLARE_INT/FLOAT/BOOL/STR when
  // isArray is set and this declare is bound directly from a call's argument
  // (i.e. it's a parameter, not a plain local array declaration). 0 = not a
  // parameter bind; 1 = pop 'arraySize' (value, NONE flag) pairs in order,
  // staged by the caller one per element (list/variable-copy/broadcast form).
  int arrayBindMode;
  
  // Element index within the source array, used by OP_PUSH_ARR_ELEMENT_TO_STAGE
  // / OP_PUSH_STR_ARR_ELEMENT_TO_STAGE to read one specific element of an
  // existing array (rather than a runtime-popped index) when a caller passes
  // an existing array variable as an argument.
  int elementIndex;
  
  // Used by OP_INPUT_STR: true if a prompt was written before ";" (e.g.
  // input "Name: ";), false for a bare "input;". When true, the prompt
  // itself is resolved the same way any other string source is (literal,
  // variable, or sourceFromArgStack for a nested string-producing value) and
  // printed with no trailing newline before reading a line from stdin.
  int hasPrompt;
  
  // Destination variables for OP_SCAN_STRING (input "<fmt>", var1, var2;).
  // One entry per variable, in the order they appear after the format
  // string. Grows as needed, so there's no fixed cap on how many.
  int* scanVarIndex;
  int* scanVarIsLocal;
  int scanVarCount;
  
  // Format string for OP_SSCANF specifically -- separate from stringLiteral,
  // since that field is already used to resolve sscanf's SOURCE string when
  // the source itself is a literal. Always a literal (checked at compile
  // time), unlike the source, which can be any string expression.
  char* scanFormat;
  
  // Which built-in function OP_CALL_BUILTIN should run -- see BuiltinId in
  // elvm.c.
  int builtinId;
  
  // Which plugin native OP_CALL_NATIVE should run -- an index into the
  // registry in plugin.c.
  int nativeIndex;
  
  // The dictionary key is on top of the string-value stack instead of being
  // the literal in stringLiteral. Used by the OP_DICT_* instructions.
  int keyFromStack;
  
  // OP_DICT_UPDATE: bit 0 set subtracts instead of adds, bit 1 set means the
  // number added came out of dictionary math, so a whole number counts as an
  // int. OP_DICT_CMP: the comparison. OP_DICT_SET_NUM: 1 stores a whole
  // number as an int. OP_PRINT_VALUE: 1 writes a whole number without
  // exponent. OP_DICT_GET_NUM reading a bool: 1 also accepts a number
  // (non-zero is true).
  int dictOp;
  
  // The dictionary of an OP_DICT_* instruction comes off the dictionary
  // reference stack instead of from variable 'varIndex'. keepRef leaves the
  // reference there.
  int viaRef;
  int keepRef;
} Instruction;

// Execute bytecode
void VMRun(Instruction* code, int count, char* filename);

#endif
