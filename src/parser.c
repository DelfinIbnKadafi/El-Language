#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <limits.h>
#include "lexer.h"
#include "elvm.h"
#include "parser.h"
#include "source.h"
#include "json.h"
#include "plugin.h"

// Initial bytecode capacity
#define INITIAL_BYTECODE_CAP 256

// Bytecode storage
Instruction* bytecode;

// Current bytecode size
int bytecodeCount = 0;

// Current bytecode capacity
int bytecodeCap = 0;

// Name of the main source file, passed on to VMRun()
char* sourceFilename;

// Print a compile error as "file (line) : message", then stop. Never returns.
void CompileError(int line, char* format, ...) __attribute__((noreturn));

void CompileError(int line, char* format, ...) {
  printf("%s (%d) : ", LocationFile(line), LocationLine(line));
  
  va_list args;
  
  va_start(args, format);
  vprintf(format, args);
  va_end(args);
  
  printf("\n");
  
  exit(1);
}

static void ParserOutOfMemory(void) {
  printf("Out of memory\n");
  exit(1);
}

static int ParseIntLiteral(Token token) {
  errno = 0;
  
  char* end = NULL;
  long value = strtol(token.value, &end, 10);
  
  if(errno == ERANGE || end == token.value || *end != '\0' || value < INT_MIN || value > INT_MAX) {
    CompileError(token.line, "Integer literal out of range");
  }
  
  return (int) value;
}

static double ParseFloatLiteral(Token token) {
  errno = 0;
  
  char* end = NULL;
  double value = strtod(token.value, &end);
  
  if(errno == ERANGE || end == token.value || *end != '\0') {
    CompileError(token.line, "Float literal out of range");
  }
  
  return value;
}

// Single declared variable name and type
typedef struct {
  char name[TOKEN_MAX_LEN];
  
  VarType type;
  
  int isArray;
  int arraySize; // meaningful only when isArray is true
  int strSize;   // meaningful only when type is VAR_STR (0 means "default max")
  
  // True if this variable is local to the function currently being parsed
  // (a parameter, or a var declared anywhere in its body) rather than global.
  int isLocal;
} Symbol;

// True while parsing a function's parameter list or body, so every symbol
// declared during that span is correctly marked local (see DeclareSymbol).
// Functions cannot nest, so a simple flag (not a counter) is enough.
int insideFunctionBody = 0;

// Symbol table storage. Grows as needed -- see DeclareSymbol -- so there's
// no fixed cap on how many variables a program can have in scope at once.
Symbol* symbols;
int symbolCapacity = 0;

// Current symbol table size. At any point during parsing, symbols[0..symbolCount)
// is exactly the set of variables currently visible (every enclosing scope that
// hasn't closed yet, plus the current scope so far) -- see PushScope/PopScope.
int symbolCount = 0;

// Highest symbolCount has ever reached. This is the true peak number of
// variables simultaneously in scope anywhere in the program, so it's what
// the VM sizes its own storage to once compilation finishes -- see
// variableSlotCount in elvm.h.
int peakSymbolCount = 0;

// Stack of block scopes. Each entry records the symbolCount snapshot from the
// moment that scope was entered, so closing it can "forget" every variable
// declared since then in O(1), making their name (and physical VM slot index)
// available for reuse by a later sibling block. No shadowing is supported: a
// name still visible from any open enclosing scope makes a redeclaration an
// error, exactly like the existing (pre-scoping) duplicate-name check.
// Grows as needed, so there's no fixed cap on nested block depth.
int* scopeStack;
int scopeCapacity = 0;
int scopeDepth = 0;

// Enter a new block scope (if/else/for/while body).
void PushScope(int line) {
  (void)line; // no longer used to report a cap, kept for call-site compatibility
  
  if(scopeDepth >= scopeCapacity) {
    int newCapacity = scopeCapacity == 0 ? 16 : scopeCapacity * 2;
    int* newStack = realloc(scopeStack, (size_t) newCapacity * sizeof(int));

    if(newStack == NULL) {
      ParserOutOfMemory();
    }

    scopeCapacity = newCapacity;
    scopeStack = newStack;
  }
  
  scopeStack[scopeDepth++] = symbolCount;
}

// Leave the current block scope, forgetting every variable declared inside it.
void PopScope(void) {
  symbolCount = scopeStack[--scopeDepth];
}

// Find variable index by name, or -1 if not declared
int FindSymbol(char* name) {
  for(int i = 0; i < symbolCount; i++) {
    if(strcmp(symbols[i].name, name) == 0) {
      return i;
    }
  }
  
  return -1;
}

// A declared function's signature and where its compiled body lives.
typedef struct {
  char name[TOKEN_MAX_LEN];
  
  int paramCount;
  int paramCapacity;
  VarType* paramTypes;
  int* paramVarIndex;
  int* paramStrSize;
  
  // Array parameters only. paramIsArray[i] marks whether parameter i is an
  // array (rather than scalar); paramArraySize[i] is its required size, set
  // in the signature just like a normal array declaration.
  int* paramIsArray;
  int* paramArraySize;
  
  // Meaningful only when hasReturnValue is true. Inferred from the function's
  // own 'return' statements (int/float widen like everywhere else in this
  // language; bool/str must match every other typed return exactly).
  VarType returnType;
  int hasReturnValue;
  
  // True if this function returns an array rather than a scalar. Size/element
  // type (returnType/returnStrSize) are taken from whichever array variable
  // the first 'return' statement returns; every later 'return' must return an
  // array of that exact same size and type.
  int returnsArray;
  int returnArraySize;
  int returnStrSize;
  
  // Bytecode index of the function's first real instruction, right after its
  // parameter-binding declares. Known before the body is parsed, so a
  // function calling itself resolves correctly without any forward declaration.
  int bodyStart;
  
  // Bytecode positions of 'return;' statements compiled before hasReturnValue
  // was known yet, needing a fixup once (if) it becomes known -- see
  // ParseReturnStatement. Grows as needed.
  int* pendingBareReturns;
  int* pendingBareReturnLines;
  int pendingBareReturnCapacity;
  int pendingBareReturnCount;
  
  // True if a call to this function from inside its own body (recursion) was
  // compiled while its return kind wasn't known yet -- e.g. the recursive
  // case is written before the base case. That call is compiled optimistically
  // as if it returns a plain int/float/bool value (see ParseFunctionCallArgs);
  // this is checked once the function's real return kind is known, at the end
  // of its definition, and rejected only if that optimism turned out wrong.
  int hadTentativeSelfCall;
  int tentativeSelfCallLine;
  
  // True for a native function added by a plugin: it has no body in the
  // bytecode, a call runs OP_CALL_NATIVE for plugin native 'nativeIndex'
  // instead of jumping to bodyStart.
  int isNative;
  int nativeIndex;
} FunctionSymbol;

// Function table storage. Grows as needed -- see DeclareFunction -- so
// there's no fixed cap on how many functions a program can declare.
FunctionSymbol* functionSymbols;
int functionSymbolCapacity = 0;
int functionSymbolCount = 0;

// Index into functionSymbols of the function currently being defined, or -1
// at the top level. Functions cannot nest, so a single index is enough.
int currentFunctionIndex = -1;

// Find function index by name, or -1 if not declared
int FindFunction(char* name) {
  for(int i = 0; i < functionSymbolCount; i++) {
    if(strcmp(functionSymbols[i].name, name) == 0) {
      return i;
    }
  }
  
  return -1;
}

// What kind of value a builtin function's argument at a given position must
// be. ARG_NUMERIC is int or float only (bool is not accepted, matching how
// %d/%f work in format()); ARG_STR is a plain string; ARG_ANY accepts
// str/int/float/bool (only int()/float()/str() use this); ARG_INT_STRICT
// rejects a float value outright (only random() uses this); ARG_DICT is a
// whole dictionary variable (only the dictionary functions use this).
typedef enum { ARG_NUMERIC, ARG_STR, ARG_ANY, ARG_INT_STRICT, ARG_DICT } BuiltinArgKind;

// What a builtin function returns. RET_WIDEN means "int if every argument
// was int, float if any argument was float" -- the same widening rule the
// language's own +/-/* operators already use (see abs()/min()/max()).
typedef enum { RET_INT, RET_FLOAT, RET_STR, RET_WIDEN, RET_BOOL } BuiltinReturnKind;

typedef struct {
  char* name;
  int argCount;
  BuiltinArgKind argKinds[2];
  BuiltinReturnKind returnKind;
  int builtinId;
} BuiltinDef;

// int(), float(), and str() are handled separately (see ParseNumericFactor
// and ParseStringValue) since their names are reserved type keywords, not
// identifiers. len() is also handled separately when its argument is an
// array (its size is a compile-time constant then) -- it only reaches
// BUILTIN_LEN here for a str argument.
BuiltinDef builtinTable[] = {
  {"len",    1, {ARG_STR, ARG_STR},         RET_INT,   BUILTIN_LEN},
  {"abs",    1, {ARG_NUMERIC, ARG_NUMERIC}, RET_WIDEN, BUILTIN_ABS},
  {"min",    2, {ARG_NUMERIC, ARG_NUMERIC}, RET_WIDEN, BUILTIN_MIN},
  {"max",    2, {ARG_NUMERIC, ARG_NUMERIC}, RET_WIDEN, BUILTIN_MAX},
  {"pow",    2, {ARG_NUMERIC, ARG_NUMERIC}, RET_FLOAT, BUILTIN_POW},
  {"sqrt",   1, {ARG_NUMERIC, ARG_NUMERIC}, RET_FLOAT, BUILTIN_SQRT},
  {"round",  1, {ARG_NUMERIC, ARG_NUMERIC}, RET_INT,   BUILTIN_ROUND},
  {"floor",  1, {ARG_NUMERIC, ARG_NUMERIC}, RET_INT,   BUILTIN_FLOOR},
  {"ceil",   1, {ARG_NUMERIC, ARG_NUMERIC}, RET_INT,   BUILTIN_CEIL},
  {"upper",  1, {ARG_STR, ARG_STR},         RET_STR,   BUILTIN_UPPER},
  {"lower",  1, {ARG_STR, ARG_STR},         RET_STR,   BUILTIN_LOWER},
  {"trim",   1, {ARG_STR, ARG_STR},         RET_STR,   BUILTIN_TRIM},
  {"random", 2, {ARG_INT_STRICT, ARG_INT_STRICT}, RET_INT, BUILTIN_RANDOM},
  {"sleep",  1, {ARG_INT_STRICT, ARG_INT_STRICT}, RET_INT,   BUILTIN_SLEEP},
  {"has_key",    2, {ARG_DICT, ARG_STR},        RET_BOOL,  BUILTIN_HAS_KEY},
  {"remove_key", 2, {ARG_DICT, ARG_STR},        RET_BOOL,  BUILTIN_REMOVE_KEY},
  {"key_at",     2, {ARG_DICT, ARG_INT_STRICT}, RET_STR,   BUILTIN_KEY_AT}
};

#define BUILTIN_COUNT (int) (sizeof(builtinTable) / sizeof(builtinTable[0]))

int FindBuiltin(char* name) {
  for(int i = 0; i < BUILTIN_COUNT; i++) {
    if(strcmp(builtinTable[i].name, name) == 0) {
      return i;
    }
  }
  
  return -1;
}


// True if a call to 'funcIndex' can be used as a plain int/float/bool value
// at this point in compilation. If the function's return kind isn't known
// yet, that's only ever allowed for a call to itself (recursion) -- and only
// optimistically: the call itself (OP_CALL) doesn't push or expect any
// value, the real value is pushed by whichever 'return' inside the function
// body actually runs, so guessing "plain scalar value" here is safe exactly
// when the function's real kind later resolves to that. The guess is
// recorded so ParseFunctionDefinition can reject it once the real kind is
// known, if it turns out wrong (void, or a string).
int CanUseCallAsScalarValue(int funcIndex, int line) {
  FunctionSymbol* func = &functionSymbols[funcIndex];
  
  if(func->hasReturnValue) {
    return !func->returnsArray && func->returnType != VAR_STR && func->returnType != VAR_DICT;
  }
  
  if(funcIndex != currentFunctionIndex) {
    return 0;
  }
  
  func->hadTentativeSelfCall = 1;
  func->tentativeSelfCallLine = line;
  
  return 1;
}

// Register new variable, error if name already declared
int DeclareSymbol(char* name, VarType type, int isArray, int arraySize, int strSize, int line) {
  if(FindSymbol(name) != -1) {
    CompileError(line, "Variable '%s' already declared", name);
  }
  
  if(symbolCount >= symbolCapacity) {
    int newCapacity = symbolCapacity == 0 ? 64 : symbolCapacity * 2;
    Symbol* newSymbols = realloc(symbols, (size_t) newCapacity * sizeof(Symbol));

    if(newSymbols == NULL) {
      ParserOutOfMemory();
    }

    symbolCapacity = newCapacity;
    symbols = newSymbols;
  }
  
  strncpy(symbols[symbolCount].name, name, TOKEN_MAX_LEN - 1);
  symbols[symbolCount].name[TOKEN_MAX_LEN - 1] = '\0';
  
  symbols[symbolCount].type = type;
  symbols[symbolCount].isArray = isArray;
  symbols[symbolCount].arraySize = arraySize;
  symbols[symbolCount].strSize = strSize;
  symbols[symbolCount].isLocal = insideFunctionBody;
  
  symbolCount++;
  
  if(symbolCount > peakSymbolCount) {
    peakSymbolCount = symbolCount;
  }
  
  return symbolCount - 1;
}

// Add one instruction, growing storage if needed. Returns the index it was stored at.
int EmitInstruction(Instruction instruction) {
  if(bytecodeCount >= bytecodeCap) {
    int newCapacity = bytecodeCap == 0 ? INITIAL_BYTECODE_CAP : bytecodeCap * 2;
    Instruction* newBytecode = realloc(bytecode, (size_t) newCapacity * sizeof(Instruction));

    if(newBytecode == NULL) {
      ParserOutOfMemory();
    }

    bytecodeCap = newCapacity;
    bytecode = newBytecode;
  }
  
  bytecode[bytecodeCount] = instruction;
  
  return bytecodeCount++;
}

// Re-emit a previously emitted range of instructions [start, end). Used to
// duplicate an array index's bytecode for variabel[i]++ / variabel[i]--,
// which need to evaluate the index once for the read and once for the write.
void DuplicateInstructions(int start, int end) {
  for(int i = start; i < end; i++) {
    EmitInstruction(bytecode[i]);
  }
}

// Result of parsing a numeric expression: lookahead token and resulting type
typedef struct {
  Token next;
  
  VarType type;
  
  // True if the whole expression is one dictionary entry read as a number,
  // like dict["age"]. Its static type is float (it can hold an int or a
  // float), but a spot that needs an int (an int variable, an array index)
  // can still take it with a check when the program runs -- see
  // AdaptDictReadToInt.
  int dictBare;
  
  // True if a dictionary number went into this expression (dict["a"] + 1).
  // Such a result is a float because the compiler does not know the type of
  // the entry, but a spot that needs an int takes it if it is a whole number
  // when the program runs, and a dictionary stores it as an int if it is whole.
  int fromDict;
} ExprResult;

// Result of parsing a string value: lookahead token, literal text, and source variable
typedef struct {
  Token next;
  
  // Heap-allocated (from the token that produced it), unbounded length
  char* literal;
  
  int srcVarIndex;
  int srcIsArray;
  int srcIsLocal;
  
  // True if this value came from a function call (its string return value is
  // sitting on top of the string-value stack), instead of a literal or an
  // existing variable -- consumers must emit sourceFromArgStack instead of
  // using literal/srcVarIndex.
  int sourceFromArgStack;
  
  // True if this value came from indexing an array-returning function call
  // directly (e.g. buildArr()[0]) -- the array temporarily sits on
  // returnedArrStack, with the index already sitting on the eval stack right
  // before this value is consumed. Consumers must emit
  // OP_INDEX_RETURNED_STR_ARR instead of using literal/srcVarIndex/sourceFromArgStack.
  int sourceFromReturnedArrIndex;
  
  // True if the value was literally the NONE keyword
  int isNoneLiteral;
} StringResult;

// Result of parsing a condition: lookahead token and resulting type (always bool once combined)
typedef struct {
  Token next;
  
  VarType type;
} CondResult;

// Result of parsing a bool value: lookahead token, and whether it was NONE
typedef struct {
  Token next;
  
  int isNoneLiteral;
} BoolResult;

// Result of parsing any builtin function call: lookahead token, and the
// call's actual result type (already resolved from its BuiltinReturnKind --
// RET_WIDEN becomes whichever of int/float actually applies).
typedef struct {
  Token next;
  VarType type;
} BuiltinCallResult;

// Result of parsing a function call: lookahead token, and whether/what it returns
typedef struct {
  Token next;
  
  int hasReturnValue;
  int returnsArray;
  VarType returnType;
} FunctionCallResult;

// Forward declarations, needed because parentheses / arrays make these mutually recursive
ExprResult ParseNumericExpression(Token token);
ExprResult ParseNumericIdentifier(Token token, Token afterName);
ExprResult ParseNumericTermTail(ExprResult left);
ExprResult ParseNumericExpressionTail(ExprResult left);
CondResult ParseOrExpr(Token token);
CondResult ParseConditionOperand(Token token);
CondResult ParseComparisonTail(CondResult left, int leftStart, int leftEnd);
void EmitPushStringValue(StringResult value, int line);
int LooksLikeGeneralStringValue(Token token);
CondResult ParseGeneralStringComparison(Token token);
CondResult ParseDictComparison(Token token);
Token ParseDictSourceRef(Token token, int line);
CondResult ParseAndExprTail(CondResult left);
CondResult ParseOrExprTail(CondResult left);
Token ParseStatement(Token token);
Token ParseIdentifierStatement(Token token, LexerTokenType terminator);
Token ParseIdentifierStatementFrom(Token token, Token afterName, LexerTokenType terminator);
StringResult ParseStringValue(Token token);
StringResult ParseInputExpr(Token token, Token afterInput);
StringResult ParseStringIdentifier(Token token, Token afterName);
BoolResult ParseBoolValue(Token token);
BoolResult ParseBoolIdentifier(Token token, Token afterName);
FunctionCallResult ParseFunctionCallArgs(int funcIndex, Token nameToken);
Token ParseArrayArgument(FunctionSymbol* func, int argIndex, Token nameToken, Token token);
VarType ParseAndEmitFormatArgument(Token token, Token* outNext);
BuiltinCallResult ParseBuiltinCall(int builtinIndex, Token nameToken);
ExprResult ParseLenCall(Token nameToken);
Token ParseConversionCall(char* keyword, int builtinId, Token keywordToken);
Token EmitFormatArgsAndBuild(Token fmtToken, StringResult fmtValue, LexerTokenType terminator);
StringResult ParseFormatCall(Token formatToken);
Token ParseScanInputStatement(Token fmtToken);
char* ExtractSpecifiers(char* fmtText, int* outCount);
Token ParseScanDestinationList(char* label, char* specifiers, int specifierCount,
    int** outVarIndex, int** outVarIsLocal, int* outVarCount);
Token ParseSscanfStatement(Token nameToken);
Token ParseSplitStatement(Token nameToken);

// If 'value' is a number that came out of dictionary math (dict["age"], or
// dict["age"] + 1), make it an int. The compiler does not know the type of a
// dictionary entry, so such a number is a float; this makes the program check
// that it is a whole number inside the int range when it runs. Returns 1 if
// that was done. This is what lets "var int a = dict["age"];" work.
int AdaptDictReadToInt(ExprResult* value) {
  if(!value->fromDict || value->type != VAR_FLOAT) {
    return 0;
  }
  
  if(value->dictBare && bytecodeCount > 0 && bytecode[bytecodeCount - 1].opcode == OP_DICT_GET_NUM) {
    // A single entry: the read itself does the check
    bytecode[bytecodeCount - 1].valueType = VAR_INT;
  } else {
    Instruction check = {0};
    
    check.opcode = OP_NUM_TO_INT_CHECKED;
    check.line = value->next.line;
    
    EmitInstruction(check);
  }
  
  value->type = VAR_INT;
  value->dictBare = 0;
  value->fromDict = 0;
  
  return 1;
}

// A reference to a dictionary, or to one entry of it: name, then (for an
// array of dictionaries) the element index, then any number of ["key"]. In
// dict["a"]["b"], "a" holds a dictionary and "b" is the entry that is meant.
typedef struct {
  // Symbol of the dictionary variable
  int symIndex;
  
  // True if a key followed, as in dict["key"], false for the whole dictionary
  int hasKey;
  
  // The (last) key when it was written as a string literal. Otherwise NULL
  // and keyFromStack is set: the key is an expression, already evaluated onto
  // the string-value stack.
  char* keyLiteral;
  int keyFromStack;
  
  // The dictionary the key belongs to is on the dictionary reference stack
  // (a dictionary inside another one, or a whole dictionary that was made
  // into a reference) and not in the variable. keepRef: leave it there.
  int viaRef;
  int keepRef;
  
  // Lookahead token after the reference
  Token next;
} DictAccess;

// Parse a reference to the dictionary variable 'nameToken' ('afterName' is
// the token already read after it). Emits the code for the element index and
// the keys, leaving the last key on the string-value stack (unless it is a
// literal) for the dictionary instruction that the caller emits next (see
// MakeDictInstruction). Keys before the last one go into dictionaries inside
// dictionaries, those are followed right away with reference instructions.
DictAccess ParseDictAccess(Token nameToken, Token afterName) {
  DictAccess access = {0};
  int index = FindSymbol(nameToken.value);
  Token token = afterName;
  int navigated = 0;
  
  access.symIndex = index;
  
  if(symbols[index].isArray) {
    if(token.type != TOKEN_LBRACKET) {
      CompileError(nameToken.line, "Variable '%s' is an array of dictionaries and must be indexed", nameToken.value);
    }
    
    Token firstToken = LexerNext();
    
    if(firstToken.type == TOKEN_LIT_STRING) {
      CompileError(firstToken.line, "'%s' is an array of dictionaries: write the element number first, like %s[0][\"key\"]", nameToken.value, nameToken.value);
    }
    
    ExprResult element = ParseNumericExpression(firstToken);
    
    AdaptDictReadToInt(&element);
    
    if(element.type != VAR_INT) {
      CompileError(nameToken.line, "Array index must be an int");
    }
    
    if(element.next.type != TOKEN_RBRACKET) {
      CompileError(element.next.line, "Expected ]");
    }
    
    token = LexerNext();
  }
  
  while(token.type == TOKEN_LBRACKET) {
    Token keyToken = LexerNext();
    char* literal = NULL;
    int fromStack = 0;
    Token afterKey;
    
    if(keyToken.type == TOKEN_LIT_NUMBER || keyToken.type == TOKEN_LIT_FLOAT) {
      CompileError(keyToken.line, "A dictionary key must be a string, like %s[\"name\"]", nameToken.value);
    }
    
    if(keyToken.type == TOKEN_LIT_STRING) {
      literal = keyToken.value;
      afterKey = LexerNext();
    } else {
      StringResult key = ParseStringValue(keyToken);
      
      EmitPushStringValue(key, keyToken.line);
      
      fromStack = 1;
      afterKey = key.next;
    }
    
    if(afterKey.type != TOKEN_RBRACKET) {
      CompileError(afterKey.line, "Expected ]");
    }
    
    Token following = LexerNext();
    
    if(following.type == TOKEN_LBRACKET) {
      // This key holds a dictionary, and the next key is looked up in it
      if(!navigated) {
        Instruction base = {0};
        
        base.opcode = OP_DICT_REF_VAR;
        base.varIndex = index;
        base.isLocal = symbols[index].isLocal;
        base.destIsArray = symbols[index].isArray;
        base.line = nameToken.line;
        
        EmitInstruction(base);
        
        navigated = 1;
      }
      
      Instruction child = {0};
      
      child.opcode = OP_DICT_REF_CHILD;
      child.viaRef = 1;
      child.stringLiteral = literal;
      child.keyFromStack = fromStack;
      child.line = keyToken.line;
      
      EmitInstruction(child);
      
      token = following;
      continue;
    }
    
    access.hasKey = 1;
    access.keyLiteral = literal;
    access.keyFromStack = fromStack;
    access.viaRef = navigated;
    access.next = following;
    
    return access;
  }
  
  access.next = token;
  
  return access;
}

// Make 'access' a reference on the dictionary reference stack, if it is not
// one yet. If it has a key, that key has to hold a dictionary, and the
// reference is to that dictionary. This is for the places that take a whole
// dictionary: len(), has_key(), print, copying.
void DictAccessToRef(DictAccess* access, int line) {
  if(!access->viaRef) {
    Instruction base = {0};
    
    base.opcode = OP_DICT_REF_VAR;
    base.varIndex = access->symIndex;
    base.isLocal = symbols[access->symIndex].isLocal;
    base.destIsArray = symbols[access->symIndex].isArray;
    base.line = line;
    
    EmitInstruction(base);
  }
  
  if(access->hasKey) {
    Instruction child = {0};
    
    child.opcode = OP_DICT_REF_CHILD;
    child.viaRef = 1;
    child.stringLiteral = access->keyLiteral;
    child.keyFromStack = access->keyFromStack;
    child.line = line;
    
    EmitInstruction(child);
  }
  
  access->viaRef = 1;
  access->hasKey = 0;
  access->keyLiteral = NULL;
  access->keyFromStack = 0;
}

// An OP_DICT_* instruction aimed at the dictionary (and key) of 'access'
Instruction MakeDictInstruction(Opcode opcode, DictAccess* access, int line) {
  Instruction instruction = {0};
  
  instruction.opcode = opcode;
  
  // Through a reference the dictionary is not named by a variable
  if(!access->viaRef) {
    instruction.varIndex = access->symIndex;
    instruction.isLocal = symbols[access->symIndex].isLocal;
    instruction.destIsArray = symbols[access->symIndex].isArray;
  }
  
  instruction.stringLiteral = access->keyLiteral;
  instruction.keyFromStack = access->keyFromStack;
  instruction.viaRef = access->viaRef;
  instruction.keepRef = access->keepRef;
  instruction.line = line;
  
  return instruction;
}

// Error for a dictionary used without its key where a single value is needed
void RequireDictKey(DictAccess* access, Token nameToken) {
  if(!access->hasKey) {
    CompileError(nameToken.line, "Dictionary '%s' needs a key here, like %s[\"key\"]", nameToken.value, nameToken.value);
  }
}

// Parse an optional array index following an identifier that resolves to symbol
// 'symbolIndex'. 'nameToken' identifies the variable for error messages, and
// 'afterName' is the token already read immediately after the identifier.
//
// If the symbol is an array, '[' is required: the index expression is parsed
// and its bytecode emitted (pushing the index onto the numeric stack), and the
// token following ']' is returned. If the symbol is not an array, '[' is
// rejected. Returns the lookahead token that follows the (optional) index.
Token ParseArrayIndex(int symbolIndex, Token nameToken, Token afterName) {
  if(symbols[symbolIndex].isArray) {
    if(afterName.type != TOKEN_LBRACKET) {
      CompileError(nameToken.line, "Variable '%s' is an array and must be indexed", nameToken.value);
    }
    
    ExprResult index = ParseNumericExpression(LexerNext());
    
    AdaptDictReadToInt(&index);
    
    if(index.type != VAR_INT) {
      CompileError(nameToken.line, "Array index must be an int");
    }
    
    if(index.next.type != TOKEN_RBRACKET) {
      CompileError(index.next.line, "Expected ]");
    }
    
    return LexerNext();
  }
  
  if(afterName.type == TOKEN_LBRACKET) {
    CompileError(nameToken.line, "Variable '%s' is not an array", nameToken.value);
  }
  
  return afterName;
}

// Parse one array-typed argument to a function call, in any of its three
// forms, and emit the bytecode to stage exactly 'paramArraySize' values
// (one push per element, in order) for the callee's array parameter declare
// to pop back out -- see ParseParameterList/OP_DECLARE_* for the other half.
//   - list literal:       func([1, 2, 3])  -- element count must match exactly
//   - broadcast:          func(10)         -- one value, repeated for every element
//   - existing variable:  func(myArr)      -- must be an array of the same
//                                             size and element type
Token ParseArrayArgument(FunctionSymbol* func, int argIndex, Token nameToken, Token token) {
  VarType paramType = func->paramTypes[argIndex];
  int paramSize = func->paramArraySize[argIndex];
  
  if(token.type == TOKEN_LBRACKET) {
    // List literal form: one value per element, must match the parameter's
    // declared size exactly (no partial-fill-with-NONE here, unlike a normal
    // "var int arr[5] = {1,2};" initializer -- every element needs a real
    // value to pass into the function).
    Token itemToken = LexerNext();
    int count = 0;
    
    if(itemToken.type != TOKEN_RBRACKET) {
      while(1) {
        if(count >= paramSize) {
          CompileError(nameToken.line, "Too many values for array parameter %d of function '%s' (expected %d)", argIndex + 1, func->name, paramSize);
        }
        
        if(paramType == VAR_STR) {
          StringResult value = ParseStringValue(itemToken);
          
          Instruction push = {0};
          
          push.opcode = OP_PUSH_STRING_VALUE;
          push.storeNone = value.isNoneLiteral;
          push.srcVarIndex = value.srcVarIndex;
          push.srcIsArray = value.srcIsArray;
          push.srcIsLocal = value.srcIsLocal;
          push.sourceFromArgStack = value.sourceFromArgStack;
          push.sourceFromReturnedArrIndex = value.sourceFromReturnedArrIndex;
          push.line = nameToken.line;
          
          push.stringLiteral = value.literal;
          
          EmitInstruction(push);
          
          itemToken = value.next;
        } else if(paramType == VAR_BOOL) {
          BoolResult value = ParseBoolValue(itemToken);
          
          itemToken = value.next;
        } else {
          ExprResult value = ParseNumericExpression(itemToken);
          
          if(paramType == VAR_INT) {
            AdaptDictReadToInt(&value);
          }
          
          if(paramType == VAR_INT && value.type == VAR_FLOAT) {
            CompileError(nameToken.line, "Cannot use a float value in int array parameter %d of function '%s'", argIndex + 1, func->name);
          }
          
          itemToken = value.next;
        }
        
        // The callee pops one NONE flag and one value per element, in
        // reverse element order. Keep the flag paired with the value on the
        // numeric stack; string values themselves use the separate string
        // stack, but their NONE flags still live on the numeric stack.
        Instruction flag = {0};
        
        flag.opcode = OP_PUSH_LAST_NONE_FLAG;
        flag.valueType = paramType == VAR_STR ? VAR_STR : VAR_INT;
        flag.line = nameToken.line;
        
        EmitInstruction(flag);
        
        count++;
        
        if(itemToken.type == TOKEN_COMMA) {
          itemToken = LexerNext();
          continue;
        }
        
        break;
      }
    }
    
    if(count != paramSize) {
      CompileError(nameToken.line, "Array parameter %d of function '%s' expects exactly %d values, got %d", argIndex + 1, func->name, paramSize, count);
    }
    
    if(itemToken.type != TOKEN_RBRACKET) {
      CompileError(itemToken.line, "Expected ]");
    }
    
    // Elements were pushed in order (element 0 first); the callee's declare
    // pops them back out in reverse, so element 0 ends up on top last,
    // matching how the callee expects to unwind them.
    return LexerNext();
  }
  
  if(token.type == TOKEN_IDENTIFIER) {
    int index = FindSymbol(token.value);
    
    if(index != -1 && symbols[index].isArray) {
      // Existing array variable form: copy its elements across, one push
      // per element, reading directly from the source array at each fixed
      // position (known at compile time, no runtime index needed).
      if(symbols[index].type != paramType) {
        CompileError(token.line, "Array argument %d of function '%s' has the wrong element type", argIndex + 1, func->name);
      }
      
      if(symbols[index].arraySize != paramSize) {
        CompileError(token.line, "Array argument %d of function '%s' must have exactly %d elements (variable '%s' has %d)", argIndex + 1, func->name, paramSize, token.value, symbols[index].arraySize);
      }
      
      for(int i = 0; i < paramSize; i++) {
        Instruction push = {0};
        
        push.opcode = (paramType == VAR_STR) ? OP_PUSH_STR_ARR_ELEMENT_TO_STAGE : OP_PUSH_ARR_ELEMENT_TO_STAGE;
        push.varIndex = index;
        push.isLocal = symbols[index].isLocal;
        push.elementIndex = i;
        push.line = nameToken.line;
        
        EmitInstruction(push);
        
        // Stage this element's NONE status alongside its value, so passing an
        // array preserves NONE per element instead of just on the last one.
        Instruction flag = {0};
        
        flag.opcode = OP_PUSH_LAST_NONE_FLAG;
        flag.valueType = (paramType == VAR_STR) ? VAR_STR : VAR_INT;
        flag.line = nameToken.line;
        
        EmitInstruction(flag);
      }
      
      return LexerNext();
    }
  }
  
  // Broadcast form: one value, expanded to 'paramSize' identical pushes.
  // The expression is evaluated once and duplicated, rather than
  // re-evaluated paramSize times (matters if it were ever a function call).
  if(paramType == VAR_STR) {
    StringResult value = ParseStringValue(token);
    
    Instruction push = {0};
    
    push.opcode = OP_PUSH_STRING_VALUE;
    push.storeNone = value.isNoneLiteral;
    push.srcVarIndex = value.srcVarIndex;
    push.srcIsArray = value.srcIsArray;
    push.srcIsLocal = value.srcIsLocal;
    push.sourceFromArgStack = value.sourceFromArgStack;
    push.sourceFromReturnedArrIndex = value.sourceFromReturnedArrIndex;
    push.line = nameToken.line;
    
    push.stringLiteral = value.literal;
    
    EmitInstruction(push);
    
    for(int i = 1; i < paramSize; i++) {
      Instruction dup = {0};
      
      dup.opcode = OP_DUP_STRING_VALUE;
      dup.line = nameToken.line;
      
      EmitInstruction(dup);
    }
    
    // OP_DUP_STRING_VALUE preserves the NONE flag, so all copies share it.
    for(int i = 0; i < paramSize; i++) {
      Instruction flag = {0};
      
      flag.opcode = OP_PUSH_LAST_NONE_FLAG;
      flag.valueType = VAR_STR;
      flag.line = nameToken.line;
      
      EmitInstruction(flag);
    }
    
    return value.next;
  }
  
  if(paramType == VAR_BOOL) {
    BoolResult value = ParseBoolValue(token);
    
    Instruction firstFlag = {0};
    firstFlag.opcode = OP_PUSH_LAST_NONE_FLAG;
    firstFlag.line = nameToken.line;
    EmitInstruction(firstFlag);
    
    // Each element is staged as a value/flag pair because the callee pops
    // those pairs in reverse order from the shared numeric stack.
    for(int i = 1; i < paramSize; i++) {
      Instruction dup = {0};
      dup.opcode = OP_DUP_ARRAY_ARG_VALUE;
      dup.line = nameToken.line;
      EmitInstruction(dup);
      
      Instruction flag = {0};
      flag.opcode = OP_PUSH_LAST_NONE_FLAG;
      flag.line = nameToken.line;
      EmitInstruction(flag);
    }
    
    return value.next;
  }
  
  ExprResult value = ParseNumericExpression(token);
  
  if(paramType == VAR_INT) {
    AdaptDictReadToInt(&value);
  }
  
  if(paramType == VAR_INT && value.type == VAR_FLOAT) {
    CompileError(nameToken.line, "Cannot use a float value in int array parameter %d of function '%s'", argIndex + 1, func->name);
  }
  
  Instruction firstFlag = {0};
  firstFlag.opcode = OP_PUSH_LAST_NONE_FLAG;
  firstFlag.line = nameToken.line;
  EmitInstruction(firstFlag);
  
  // Duplicate the value beneath the preceding flag, then append its flag.
  // This preserves single evaluation while keeping every pair adjacent.
  for(int i = 1; i < paramSize; i++) {
    Instruction dup = {0};
    dup.opcode = OP_DUP_ARRAY_ARG_VALUE;
    dup.line = nameToken.line;
    EmitInstruction(dup);
    
    Instruction flag = {0};
    flag.opcode = OP_PUSH_LAST_NONE_FLAG;
    flag.line = nameToken.line;
    EmitInstruction(flag);
  }
  
  return value.next;
}

// Parse the parenthesized argument list of a call to function 'funcIndex'
// (already resolved by the caller), whose opening '(' has already been
// consumed. Parses one expression per parameter, checked against its
// declared type, and emits the bytecode to pass it in: numeric-family
// arguments (int/float/bool) are left on the numeric eval stack, string
// arguments are pushed onto the string-value stack. Arguments are parsed and
// pushed in their natural left-to-right order; the callee's own
// parameter-binding declares (emitted in reverse parameter order, see
// ParseFunctionDefinition) unwind them correctly. Emits the call itself last.
FunctionCallResult ParseFunctionCallArgs(int funcIndex, Token nameToken) {
  FunctionSymbol* func = &functionSymbols[funcIndex];
  
  // A plugin native collects its arguments the way a built-in function does:
  // OP_FORMAT_ARG_BEGIN, then one OP_FORMAT_ARG after each argument.
  if(func->isNative) {
    Instruction begin = {0};
    
    begin.opcode = OP_FORMAT_ARG_BEGIN;
    begin.line = nameToken.line;
    
    EmitInstruction(begin);
  }
  
  Token token = LexerNext();
  int argIndex = 0;
  
  if(token.type != TOKEN_RPAREN) {
    while(1) {
      if(argIndex >= func->paramCount) {
        CompileError(nameToken.line, "Too many arguments for function '%s'", func->name);
      }
      
      VarType paramType = func->paramTypes[argIndex];
      int valueStart = bytecodeCount;
      
      if(func->paramIsArray[argIndex]) {
        token = ParseArrayArgument(func, argIndex, nameToken, token);
      } else if(paramType == VAR_DICT) {
        // A dictionary is passed by value: the function gets a copy
        token = ParseDictSourceRef(token, nameToken.line);
        
        Instruction clone = {0};
        
        clone.opcode = OP_DICT_REF_CLONE;
        clone.line = nameToken.line;
        
        EmitInstruction(clone);
        
        if(func->isNative) {
          // Native dict args are collected through the format-arg list like
          // other native args, but the value comes from the dict-ref stack.
          Instruction argInstr = {0};
          argInstr.opcode = OP_DICT_REF_ARG;
          argInstr.viaRef = 1;
          argInstr.line = nameToken.line;
          EmitInstruction(argInstr);
        }
      } else if(paramType == VAR_STR) {
        StringResult value = ParseStringValue(token);
        
        Instruction push = {0};
        
        push.opcode = OP_PUSH_STRING_VALUE;
        push.storeNone = value.isNoneLiteral;
        push.srcVarIndex = value.srcVarIndex;
        push.srcIsArray = value.srcIsArray;
        push.srcIsLocal = value.srcIsLocal;
        push.sourceFromArgStack = value.sourceFromArgStack;
        push.sourceFromReturnedArrIndex = value.sourceFromReturnedArrIndex;
        push.line = nameToken.line;
        
        push.stringLiteral = value.literal;
        
        EmitInstruction(push);
        
        token = value.next;
      } else if(paramType == VAR_BOOL) {
        BoolResult value = ParseBoolValue(token);
        
        token = value.next;
      } else {
        // int or float parameter
        ExprResult value = ParseNumericExpression(token);
        
        if(paramType == VAR_INT) {
        
          AdaptDictReadToInt(&value);
        
        }
        
        if(paramType == VAR_INT && value.type == VAR_FLOAT) {
          CompileError(nameToken.line, "Cannot pass a float value for int parameter %d of function '%s'", argIndex + 1, func->name);
        }
        
        token = value.next;
      }
      
      if(func->isNative && paramType != VAR_DICT) {
        int valueEnd = bytecodeCount;
        int isBare = paramType != VAR_STR && valueEnd > valueStart &&
          (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
           bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
           bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
         bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
        
        Instruction argInstr = {0};
        
        argInstr.opcode = OP_FORMAT_ARG;
        argInstr.valueType = paramType;
        argInstr.propagateNone = isBare;
        argInstr.line = nameToken.line;
        
        EmitInstruction(argInstr);
      }
      
      argIndex++;
      
      if(token.type == TOKEN_COMMA) {
        token = LexerNext();
        continue;
      }
      
      break;
    }
  }
  
  if(argIndex < func->paramCount) {
    CompileError(nameToken.line, "Too few arguments for function '%s': expected %d, got %d", func->name, func->paramCount, argIndex);
  }
  
  if(token.type != TOKEN_RPAREN) {
    CompileError(token.line, "Expected )");
  }
  
  Instruction call = {0};
  
  if(func->isNative) {
    call.opcode = OP_CALL_NATIVE;
    call.nativeIndex = func->nativeIndex;
  } else {
    call.opcode = OP_CALL;
    call.jumpTarget = func->bodyStart;
  }
  
  call.line = nameToken.line;
  
  EmitInstruction(call);
  
  FunctionCallResult result = {0};
  
  result.next = LexerNext();
  result.hasReturnValue = func->hasReturnValue;
  result.returnsArray = func->returnsArray;
  result.returnType = func->returnType;
  
  if(!func->hasReturnValue && funcIndex == currentFunctionIndex) {
    // Self-recursive call made while this function's own return kind isn't
    // known yet (the recursive case is written before the base case). The
    // call itself only transfers control -- OP_CALL doesn't push or expect
    // any value -- the actual return value is pushed by whichever 'return'
    // statement inside the function body runs, so it's safe to optimistically
    // treat this call as producing a plain int/float/bool value: as long as
    // the function's real return kind later resolves to exactly that, this
    // guess was correct and nothing needs fixing up. Checked once the real
    // kind is known, at the end of the definition, and rejected only if the
    // guess turned out wrong (function ends up void, or returns a string).
    functionSymbols[currentFunctionIndex].hadTentativeSelfCall = 1;
    functionSymbols[currentFunctionIndex].tentativeSelfCallLine = nameToken.line;
    
    result.hasReturnValue = 1;
    result.returnType = VAR_INT;
  }
  
  return result;
}

// Parse a single numeric value: literal, variable (with optional array index),
// or parenthesized expression. 'token' is the already-read token to interpret.
// Parse an int/float variable reference (optionally indexed), or a function
// call returning an int/float/bool value, given the identifier token and the
// token already read immediately after it (so a caller that had to peek
// ahead to tell this apart from something else, like ParsePrintStatement,
// doesn't cause a token to be skipped by fetching it a second time).
ExprResult ParseNumericIdentifier(Token token, Token afterName) {
  ExprResult result = {0};
  
  if(afterName.type == TOKEN_LPAREN) {
    if(strcmp(token.value, "len") == 0) {
      return ParseLenCall(token);
    }
    
    int builtinIndex = FindBuiltin(token.value);
    
    if(builtinIndex != -1 && builtinTable[builtinIndex].returnKind != RET_STR) {
      BuiltinCallResult call = ParseBuiltinCall(builtinIndex, token);
      
      result.next = call.next;
      result.type = call.type;
      
      return result;
    }
    
    int funcIndex = FindFunction(token.value);
    
    if(funcIndex == -1) {
      CompileError(token.line, "Undefined function \"%s\"", token.value);
    }
    
    FunctionSymbol* func = &functionSymbols[funcIndex];
    
    if(func->hasReturnValue && func->returnsArray) {
      // Array-returning function used directly as a value: only valid when
      // immediately indexed, e.g. "buildArray()[0]" -- there's no way to use
      // a whole array as a plain numeric value otherwise.
      if(func->returnType == VAR_STR) {
        CompileError(token.line, "Function '%s' returns a string array, not a numeric/bool value", token.value);
      }
      
      FunctionCallResult call = ParseFunctionCallArgs(funcIndex, token);
      
      if(call.next.type != TOKEN_LBRACKET) {
        CompileError(call.next.line, "Function '%s' returns an array and must be indexed, e.g. %s()[0]", token.value, token.value);
      }
      
      ExprResult idxExpr = ParseNumericExpression(LexerNext());
      
      AdaptDictReadToInt(&idxExpr);
      
      if(idxExpr.type != VAR_INT) {
        CompileError(token.line, "Array index must be an int");
      }
      
      if(idxExpr.next.type != TOKEN_RBRACKET) {
        CompileError(idxExpr.next.line, "Expected ]");
      }
      
      Instruction indexInstr = {0};
      
      indexInstr.opcode = OP_INDEX_RETURNED_ARR;
      indexInstr.line = token.line;
      
      EmitInstruction(indexInstr);
      
      result.next = LexerNext();
      result.type = func->returnType;
      
      return result;
    }
    
    if(!CanUseCallAsScalarValue(funcIndex, token.line)) {
      CompileError(token.line, "Function '%s' does not return a numeric/bool value", token.value);
    }
    
    FunctionCallResult call = ParseFunctionCallArgs(funcIndex, token);
    
    result.next = call.next;
    result.type = call.returnType;
    
    return result;
  }
  
  int index = FindSymbol(token.value);
  
  if(index == -1) {
    CompileError(token.line, "Undefined symbol \"%s\"", token.value);
  }
  
  VarType type = symbols[index].type;
  
  // dict["key"] as a number: any int or float it holds. Its type is only
  // known when the program runs, so it counts as a float in math.
  if(type == VAR_DICT) {
    DictAccess access = ParseDictAccess(token, afterName);
    
    RequireDictKey(&access, token);
    
    Instruction get = MakeDictInstruction(OP_DICT_GET_NUM, &access, token.line);
    
    get.valueType = VAR_FLOAT;
    
    EmitInstruction(get);
    
    result.next = access.next;
    result.type = VAR_FLOAT;
    result.dictBare = 1;
    result.fromDict = 1;
    
    return result;
  }
  
  if(type != VAR_INT && type != VAR_FLOAT) {
    CompileError(token.line, "Variable '%s' cannot be used in a math expression", token.value);
  }
  
  result.next = ParseArrayIndex(index, token, afterName);
  
  Instruction instruction = {0};
  
  instruction.opcode = symbols[index].isArray ? OP_PUSH_ARR : OP_PUSH_VAR;
  instruction.varIndex = index;
  instruction.isLocal = symbols[index].isLocal;
  instruction.line = token.line;
  
  EmitInstruction(instruction);
  
  result.type = type;
  
  return result;
}

ExprResult ParseNumericFactor(Token token) {
  ExprResult result = {0};
  
  if(token.type == TOKEN_ERROR) {
    CompileError(token.line, "%s", token.value);
  }
  
  // Unary minus, computed as (0 - value) so it reuses OP_SUB
  if(token.type == TOKEN_OP_SUB) {
    Instruction zero = {0};
    
    zero.opcode = OP_PUSH_NUMBER;
    zero.numberValue = 0;
    
    EmitInstruction(zero);
    
    ExprResult inner = ParseNumericFactor(LexerNext());
    
    Instruction sub = {0};
    
    sub.opcode = OP_SUB;
    sub.line = token.line;
    
    EmitInstruction(sub);
    
    result.type = inner.type;
    result.next = inner.next;
    result.fromDict = inner.fromDict;
    
    return result;
  }
  
  // Unary plus, no-op
  if(token.type == TOKEN_OP_ADD) {
    return ParseNumericFactor(LexerNext());
  }
  
  // Parenthesized sub-expression
  if(token.type == TOKEN_LPAREN) {
    ExprResult inner = ParseNumericExpression(LexerNext());
    
    if(inner.next.type != TOKEN_RPAREN) {
      CompileError(inner.next.line, "Expected )");
    }
    
    inner.next = LexerNext();
    
    return inner;
  }
  
  // Int literal
  if(token.type == TOKEN_LIT_NUMBER) {
    Instruction instruction = {0};
    
    instruction.opcode = OP_PUSH_NUMBER;
    instruction.numberValue = ParseIntLiteral(token);
    
    EmitInstruction(instruction);
    
    result.next = LexerNext();
    result.type = VAR_INT;
    
    return result;
  }
  
  // Float literal
  if(token.type == TOKEN_LIT_FLOAT) {
    Instruction instruction = {0};
    
    instruction.opcode = OP_PUSH_NUMBER;
    instruction.numberValue = ParseFloatLiteral(token);
    
    EmitInstruction(instruction);
    
    result.next = LexerNext();
    result.type = VAR_FLOAT;
    
    return result;
  }
  
  // Int or float variable reference, optionally indexed, or a function call
  // returning an int/float/bool value
  if(token.type == TOKEN_IDENTIFIER) {
    return ParseNumericIdentifier(token, LexerNext());
  }
  
  // int(x) / float(x) -- reserved type keywords used as a conversion call
  if(token.type == TOKEN_TYPE_INT || token.type == TOKEN_TYPE_FLOAT) {
    int builtinId = token.type == TOKEN_TYPE_INT ? BUILTIN_INT : BUILTIN_FLOAT;
    
    result.next = ParseConversionCall(token.type == TOKEN_TYPE_INT ? "int" : "float", builtinId, token);
    result.type = token.type == TOKEN_TYPE_INT ? VAR_INT : VAR_FLOAT;
    
    return result;
  }
  
  CompileError(token.line, "Expected value");
}

// Parse * and / (higher precedence)
// Continue parsing any * and / following an already-parsed leading operand
// ('left'). Split out from ParseNumericTerm so a caller that already parsed
// its own leading term (e.g. print's function-call/identifier handling) can
// still pick up any operators that follow it.
ExprResult ParseNumericTermTail(ExprResult left) {
  while(left.next.type == TOKEN_OP_MUL || left.next.type == TOKEN_OP_DIV) {
    LexerTokenType op = left.next.type;
    int opLine = left.next.line;
    
    ExprResult right = ParseNumericFactor(LexerNext());
    
    Instruction instruction = {0};
    
    if(op == TOKEN_OP_MUL) {
      instruction.opcode = OP_MUL;
    } else if(left.type == VAR_INT && right.type == VAR_INT) {
      // Both operands are int, keep integer division semantics
      instruction.opcode = OP_IDIV;
    } else {
      instruction.opcode = OP_DIV;
    }
    
    instruction.line = opLine;
    
    EmitInstruction(instruction);
    
    left.type = (left.type == VAR_FLOAT || right.type == VAR_FLOAT) ? VAR_FLOAT : VAR_INT;
    left.next = right.next;
    left.dictBare = 0;
    left.fromDict = left.fromDict || right.fromDict;
  }
  
  return left;
}

ExprResult ParseNumericTerm(Token token) {
  return ParseNumericTermTail(ParseNumericFactor(token));
}

// Continue parsing any + and - following an already-parsed leading term.
// Split out from ParseNumericExpression for the same reason as
// ParseNumericTermTail above.
ExprResult ParseNumericExpressionTail(ExprResult left) {
  while(left.next.type == TOKEN_OP_ADD || left.next.type == TOKEN_OP_SUB) {
    LexerTokenType op = left.next.type;
    
    ExprResult right = ParseNumericTerm(LexerNext());
    
    Instruction instruction = {0};
    
    instruction.opcode = (op == TOKEN_OP_ADD) ? OP_ADD : OP_SUB;
    
    EmitInstruction(instruction);
    
    left.type = (left.type == VAR_FLOAT || right.type == VAR_FLOAT) ? VAR_FLOAT : VAR_INT;
    left.next = right.next;
    left.dictBare = 0;
    left.fromDict = left.fromDict || right.fromDict;
  }
  
  return left;
}

// Parse + and - (lower precedence)
ExprResult ParseNumericExpression(Token token) {
  return ParseNumericExpressionTail(ParseNumericTerm(token));
}

// Parse a single string value: string literal, or an existing string variable
// (whole, or one array element) - no concatenation supported
StringResult ParseStringValue(Token token) {
  StringResult result = {0};
  
  if(token.type == TOKEN_ERROR) {
    CompileError(token.line, "%s", token.value);
  }
  
  if(token.type == TOKEN_KW_NONE) {
    result.isNoneLiteral = 1;
    result.srcVarIndex = -1;
    result.next = LexerNext();
    
    return result;
  }
  
  if(token.type == TOKEN_KW_INPUT) {
    return ParseInputExpr(token, LexerNext());
  }
  
  if(token.type == TOKEN_LIT_STRING) {
    result.literal = token.value;
    
    result.srcVarIndex = -1;
    result.next = LexerNext();
    
    return result;
  }
  
  if(token.type == TOKEN_KW_FORMAT) {
    return ParseFormatCall(token);
  }
  
  if(token.type == TOKEN_TYPE_STR) {
    result.next = ParseConversionCall("str", BUILTIN_STR, token);
    result.srcVarIndex = -1;
    result.sourceFromArgStack = 1;
    
    return result;
  }
  
  if(token.type == TOKEN_IDENTIFIER) {
    return ParseStringIdentifier(token, LexerNext());
  }
  
  CompileError(token.line, "Expected string value");
}

// Handles "input" (used as a value): a bare input; with no prompt, or a
// prompt that's itself resolved like any other string source (literal,
// variable, format(), or nested input). Split out from ParseStringValue,
// taking an already-peeked lookahead token, exactly like ParseStringIdentifier
// -- lets the input statement form check for the newer scan sugar
// ("input "<fmt>", var1, var2;") before committing to this ordinary parsing.
StringResult ParseInputExpr(Token token, Token afterInput) {
  StringResult result = {0};
  
  // Bare "input" (no prompt) is only valid right before whatever token
  // would end the expression in the surrounding context -- a statement's
  // ";", a function argument list's "," or ")", or a list literal's "]".
  // Anything else is the start of a prompt expression instead.
  int hasPrompt = !(afterInput.type == TOKEN_SEMICOLON || afterInput.type == TOKEN_COMMA ||
                     afterInput.type == TOKEN_RPAREN || afterInput.type == TOKEN_RBRACKET);
  
  Instruction inputInstr = {0};
  
  inputInstr.opcode = OP_INPUT_STR;
  inputInstr.line = token.line;
  inputInstr.hasPrompt = hasPrompt;
  
  if(hasPrompt) {
    StringResult prompt = ParseStringValue(afterInput);
    
    inputInstr.storeNone = prompt.isNoneLiteral;
    inputInstr.srcVarIndex = prompt.srcVarIndex;
    inputInstr.srcIsArray = prompt.srcIsArray;
    inputInstr.srcIsLocal = prompt.srcIsLocal;
    inputInstr.sourceFromArgStack = prompt.sourceFromArgStack;
    inputInstr.sourceFromReturnedArrIndex = prompt.sourceFromReturnedArrIndex;
    
    inputInstr.stringLiteral = prompt.literal;
    
    result.next = prompt.next;
  } else {
    result.next = afterInput;
  }
  
  EmitInstruction(inputInstr);
  
  // The line just read now sits on top of stringValueStack, same as a
  // string-returning function call -- consumers pop it the same way.
  result.srcVarIndex = -1;
  result.sourceFromArgStack = 1;
  
  return result;
}

// Handles a string value starting with an identifier: a string-returning
// function call (afterName is '(') or an existing string variable/array
// element. Split out from ParseStringValue, taking an already-peeked
// lookahead token, exactly like ParseNumericIdentifier -- so other code that
// also needs one token of lookahead to tell a call from a variable (e.g.
// format() argument type detection) can reuse this directly instead of
// re-reading the same token twice.
StringResult ParseStringIdentifier(Token token, Token afterName) {
  StringResult result = {0};
  
  if(afterName.type == TOKEN_LPAREN) {
    int builtinIndex = FindBuiltin(token.value);
    
    if(builtinIndex != -1 && builtinTable[builtinIndex].returnKind == RET_STR) {
      BuiltinCallResult call = ParseBuiltinCall(builtinIndex, token);
      
      result.next = call.next;
      result.srcVarIndex = -1;
      result.sourceFromArgStack = 1;
      
      return result;
    }
    
    int funcIndex = FindFunction(token.value);
    
    if(funcIndex == -1) {
      CompileError(token.line, "Undefined function \"%s\"", token.value);
    }
    
    FunctionSymbol* func = &functionSymbols[funcIndex];
    
    if(func->hasReturnValue && func->returnsArray) {
      if(func->returnType != VAR_STR) {
        CompileError(token.line, "Function '%s' does not return a string value", token.value);
      }
      
      FunctionCallResult call = ParseFunctionCallArgs(funcIndex, token);
      
      if(call.next.type != TOKEN_LBRACKET) {
        CompileError(call.next.line, "Function '%s' returns an array and must be indexed, e.g. %s()[0]", token.value, token.value);
      }
      
      ExprResult idxExpr = ParseNumericExpression(LexerNext());
      
      AdaptDictReadToInt(&idxExpr);
      
      if(idxExpr.type != VAR_INT) {
        CompileError(token.line, "Array index must be an int");
      }
      
      if(idxExpr.next.type != TOKEN_RBRACKET) {
        CompileError(idxExpr.next.line, "Expected ]");
      }
      
      result.next = LexerNext();
      result.srcVarIndex = -1;
      result.sourceFromReturnedArrIndex = 1;
      
      return result;
    }
    
    if(!func->hasReturnValue || func->returnType != VAR_STR) {
      CompileError(token.line, "Function '%s' does not return a string value", token.value);
    }
    
    FunctionCallResult call = ParseFunctionCallArgs(funcIndex, token);
    
    result.next = call.next;
    result.srcVarIndex = -1;
    result.sourceFromArgStack = 1;
    
    return result;
  }
  
  int index = FindSymbol(token.value);
  
  if(index == -1) {
    CompileError(token.line, "Undefined symbol \"%s\"", token.value);
  }
  
  // dict["key"] as a string: the entry has to hold a str
  if(symbols[index].type == VAR_DICT) {
    DictAccess access = ParseDictAccess(token, afterName);
    
    RequireDictKey(&access, token);
    
    Instruction get = MakeDictInstruction(OP_DICT_GET_STR, &access, token.line);
    
    get.valueType = VAR_STR;
    
    EmitInstruction(get);
    
    result.next = access.next;
    result.srcVarIndex = -1;
    result.sourceFromArgStack = 1;
    
    return result;
  }
  
  if(symbols[index].type != VAR_STR) {
    CompileError(token.line, "Variable '%s' is not a string", token.value);
  }
  
  result.next = ParseArrayIndex(index, token, afterName);
  result.srcVarIndex = index;
  result.srcIsArray = symbols[index].isArray;
  result.srcIsLocal = symbols[index].isLocal;
  
  return result;
}

// Parse a single bool value: true/false literal, NONE, or an existing bool
// variable (whole, or one array element) - no math allowed
BoolResult ParseBoolValue(Token token) {
  BoolResult result = {0};
  
  if(token.type == TOKEN_ERROR) {
    CompileError(token.line, "%s", token.value);
  }
  
  if(token.type == TOKEN_KW_NONE) {
    result.isNoneLiteral = 1;
    result.next = LexerNext();
    
    return result;
  }
  
  if(token.type == TOKEN_LIT_BOOL) {
    Instruction instruction = {0};
    
    instruction.opcode = OP_PUSH_NUMBER;
    instruction.numberValue = atoi(token.value);
    
    EmitInstruction(instruction);
    
    result.next = LexerNext();
    
    return result;
  }
  
  if(token.type == TOKEN_IDENTIFIER) {
    return ParseBoolIdentifier(token, LexerNext());
  }
  
  CompileError(token.line, "Expected bool value");
}

// Handles a bool value starting with an identifier: a bool-returning
// function call (afterName is '(') or an existing bool variable/array
// element. Split out from ParseBoolValue, taking an already-peeked
// lookahead token, exactly like ParseStringIdentifier/ParseNumericIdentifier
// -- so other code needing the same one-token lookahead (e.g. format()
// argument type detection) can reuse this directly.
BoolResult ParseBoolIdentifier(Token token, Token afterName) {
  BoolResult result = {0};
  
  if(afterName.type == TOKEN_LPAREN) {
    int builtinIndex = FindBuiltin(token.value);
    
    if(builtinIndex != -1 && builtinTable[builtinIndex].returnKind == RET_BOOL) {
      BuiltinCallResult call = ParseBuiltinCall(builtinIndex, token);
      
      result.next = call.next;
      
      return result;
    }
    
    int funcIndex = FindFunction(token.value);
    
    if(funcIndex == -1) {
      CompileError(token.line, "Undefined function \"%s\"", token.value);
    }
    
    if(!functionSymbols[funcIndex].hasReturnValue || functionSymbols[funcIndex].returnsArray ||
       functionSymbols[funcIndex].returnType != VAR_BOOL) {
      CompileError(token.line, "Function '%s' does not return a bool value", token.value);
    }
    
    FunctionCallResult call = ParseFunctionCallArgs(funcIndex, token);
    
    result.next = call.next;
    
    return result;
  }
  
  int index = FindSymbol(token.value);
  
  if(index == -1) {
    CompileError(token.line, "Undefined symbol \"%s\"", token.value);
  }
  
  // dict["key"] as a bool: the entry has to hold a bool
  if(symbols[index].type == VAR_DICT) {
    DictAccess access = ParseDictAccess(token, afterName);
    
    RequireDictKey(&access, token);
    
    Instruction get = MakeDictInstruction(OP_DICT_GET_NUM, &access, token.line);
    
    get.valueType = VAR_BOOL;
    
    EmitInstruction(get);
    
    result.next = access.next;
    
    return result;
  }
  
  if(symbols[index].type != VAR_BOOL) {
    CompileError(token.line, "Variable '%s' is not a bool", token.value);
  }
  
  Token next = ParseArrayIndex(index, token, afterName);
  
  Instruction instruction = {0};
  
  instruction.opcode = symbols[index].isArray ? OP_PUSH_ARR : OP_PUSH_VAR;
  instruction.varIndex = index;
  instruction.isLocal = symbols[index].isLocal;
  instruction.line = token.line;
  
  EmitInstruction(instruction);
  
  result.next = next;
  
  return result;
}

// Parse a single condition operand: parenthesized condition, bool value, or numeric expression.
// A parenthesized group is parsed as a full condition, so it transparently supports both
// arithmetic grouping (e.g. (a + b) > 5) and logical grouping (e.g. (a > 1) and (b > 2)).
CondResult ParseConditionOperand(Token token) {
  CondResult result = {0};
  
  if(token.type == TOKEN_LPAREN) {
    CondResult inner = ParseOrExpr(LexerNext());
    
    if(inner.next.type != TOKEN_RPAREN) {
      CompileError(inner.next.line, "Expected )");
    }
    
    inner.next = LexerNext();
    
    return inner;
  }
  
  if(token.type == TOKEN_LIT_BOOL) {
    Instruction instruction = {0};
    
    instruction.opcode = OP_PUSH_NUMBER;
    instruction.numberValue = ParseIntLiteral(token);
    
    EmitInstruction(instruction);
    
    result.type = VAR_BOOL;
    result.next = LexerNext();
    
    return result;
  }
  
  if(token.type == TOKEN_IDENTIFIER) {
    int index = FindSymbol(token.value);
    
    if(index != -1 && symbols[index].type == VAR_BOOL) {
      Token afterName = LexerNext();
      
      result.next = ParseArrayIndex(index, token, afterName);
      
      Instruction instruction = {0};
      
      instruction.opcode = symbols[index].isArray ? OP_PUSH_ARR : OP_PUSH_VAR;
      instruction.varIndex = index;
      instruction.isLocal = symbols[index].isLocal;
      instruction.line = token.line;
      
      EmitInstruction(instruction);
      
      result.type = VAR_BOOL;
      
      return result;
    }
  }
  
  // Fall back to a numeric expression (int/float literals, variables, and arithmetic parens)
  ExprResult numResult = ParseNumericExpression(token);
  
  result.type = numResult.type;
  result.next = numResult.next;
  
  return result;
}

// Continue parsing an optional trailing comparison operator + RHS operand,
// given an already-parsed leading operand ('left', spanning bytecode
// [leftStart, leftEnd) ). Split out from ParseComparison so a caller that had
// to parse its own leading operand (return statement parsing peeks ahead to
// tell a string result apart from everything else) can still pick up a
// trailing comparison.
CondResult ParseComparisonTail(CondResult left, int leftStart, int leftEnd) {
  LexerTokenType op = left.next.type;
  
  if(op == TOKEN_OP_GT || op == TOKEN_OP_LT || op == TOKEN_OP_EQ ||
     op == TOKEN_OP_GE || op == TOKEN_OP_LE || op == TOKEN_OP_NE) {
    int opLine = left.next.line;
    
    Token rhsToken = LexerNext();
    
    // "vars == NONE" / "vars != NONE": only valid directly after a bare variable reference
    if(rhsToken.type == TOKEN_KW_NONE) {
      if(op != TOKEN_OP_EQ && op != TOKEN_OP_NE) {
        CompileError(opLine, "NONE can only be compared using == or !=");
      }
      
      if(leftEnd == leftStart ||
         (bytecode[leftEnd - 1].opcode != OP_PUSH_VAR && bytecode[leftEnd - 1].opcode != OP_PUSH_ARR)) {
        CompileError(opLine, "NONE can only be compared against a variable");
      }
      
      // Discard the value that was just pushed, we only care about its NONE status
      Instruction discard = {0};
      
      discard.opcode = OP_POP;
      
      EmitInstruction(discard);
      
      Instruction checkNone = {0};
      
      checkNone.opcode = OP_PUSH_LAST_NONE_FLAG;
      checkNone.numberValue = (op == TOKEN_OP_NE) ? 1 : 0;
      
      EmitInstruction(checkNone);
      
      left.type = VAR_BOOL;
      left.next = LexerNext();
      
      return left;
    }
    
    CondResult right = ParseConditionOperand(rhsToken);
    
    Instruction instruction = {0};
    
    if(op == TOKEN_OP_GT) {
      instruction.opcode = OP_CMP_GT;
    } else if(op == TOKEN_OP_LT) {
      instruction.opcode = OP_CMP_LT;
    } else if(op == TOKEN_OP_EQ) {
      instruction.opcode = OP_CMP_EQ;
    } else if(op == TOKEN_OP_GE) {
      instruction.opcode = OP_CMP_GE;
    } else if(op == TOKEN_OP_LE) {
      instruction.opcode = OP_CMP_LE;
    } else {
      instruction.opcode = OP_CMP_NE;
    }
    
    instruction.line = opLine;
    
    EmitInstruction(instruction);
    
    left.type = VAR_BOOL;
    left.next = right.next;
  }
  
  return left;
}

// Emit an OP_PUSH_STRING_VALUE from an already-parsed StringResult, covering
// every possible source (literal, NONE, an existing variable/array element,
// a string-returning function call, or an input result) uniformly.
void EmitPushStringValue(StringResult value, int line) {
  Instruction push = {0};
  
  push.opcode = OP_PUSH_STRING_VALUE;
  push.storeNone = value.isNoneLiteral;
  push.srcVarIndex = value.srcVarIndex;
  push.srcIsArray = value.srcIsArray;
  push.srcIsLocal = value.srcIsLocal;
  push.sourceFromArgStack = value.sourceFromArgStack;
  push.sourceFromReturnedArrIndex = value.sourceFromReturnedArrIndex;
  push.line = line;
  
  push.stringLiteral = value.literal;
  
  EmitInstruction(push);
}

// True if this token starts a string value OTHER than a plain variable
// reference (a string literal, an 'input' expression, or a call to a
// function that returns a string) -- the plain-variable case is handled
// separately in ParseComparison, ahead of this check.
int LooksLikeGeneralStringValue(Token token) {
  if(token.type == TOKEN_LIT_STRING || token.type == TOKEN_KW_INPUT || token.type == TOKEN_KW_FORMAT || token.type == TOKEN_TYPE_STR) {
    return 1;
  }
  
  if(token.type == TOKEN_IDENTIFIER) {
    int funcIndex = FindFunction(token.value);
    
    if(funcIndex != -1 && functionSymbols[funcIndex].hasReturnValue && functionSymbols[funcIndex].returnType == VAR_STR) {
      return 1;
    }
    
    int builtinIndex = FindBuiltin(token.value);
    
    return builtinIndex != -1 && builtinTable[builtinIndex].returnKind == RET_STR;
  }
  
  return 0;
}

// Parses and emits code for one format() (or print/input format-sugar)
// argument, of whatever type it turns out to be, and records that type with
// an OP_FORMAT_ARG instruction so the runtime knows which specifier it can
// match and which stack to read it back from. Supports string, bool, int,
// and float arguments; a bare comparison/logical expression (e.g. a == b)
// isn't supported directly here -- assign it to a bool variable first.
VarType ParseAndEmitFormatArgument(Token token, Token* outNext) {
  VarType type;
  int line = token.line;
  int dictMath = 0;
  int valueStart = bytecodeCount;
  
  if(token.type == TOKEN_LIT_STRING || token.type == TOKEN_KW_INPUT || token.type == TOKEN_KW_FORMAT || token.type == TOKEN_TYPE_STR) {
    StringResult value = ParseStringValue(token);
    
    EmitPushStringValue(value, line);
    
    *outNext = value.next;
    type = VAR_STR;
  } else if(token.type == TOKEN_LIT_BOOL) {
    BoolResult value = ParseBoolValue(token);
    
    *outNext = value.next;
    type = VAR_BOOL;
  } else if(token.type == TOKEN_IDENTIFIER) {
    // One token of lookahead is needed to tell a function call from a plain
    // variable (mirrors ParseNumericIdentifier/ParseStringIdentifier), so
    // it's peeked once here and passed to whichever branch turns out right,
    // rather than each branch re-reading it.
    Token afterName = LexerNext();
    int isStringSymbol;
    int isBoolSymbol;
    
    if(afterName.type == TOKEN_LPAREN) {
      int funcIndex = FindFunction(token.value);
      int builtinIndex = FindBuiltin(token.value);
      
      isStringSymbol = (funcIndex != -1 && functionSymbols[funcIndex].hasReturnValue &&
        !functionSymbols[funcIndex].returnsArray && functionSymbols[funcIndex].returnType == VAR_STR) ||
        (builtinIndex != -1 && builtinTable[builtinIndex].returnKind == RET_STR);
      isBoolSymbol = funcIndex != -1 && functionSymbols[funcIndex].hasReturnValue &&
        !functionSymbols[funcIndex].returnsArray && functionSymbols[funcIndex].returnType == VAR_BOOL;
    } else {
      int index = FindSymbol(token.value);
      
      isStringSymbol = index != -1 && symbols[index].type == VAR_STR;
      isBoolSymbol = index != -1 && symbols[index].type == VAR_BOOL;
    }
    
    int isDictSymbol = afterName.type != TOKEN_LPAREN && FindSymbol(token.value) != -1 &&
      symbols[FindSymbol(token.value)].type == VAR_DICT;
    
    if(isDictSymbol) {
      DictAccess access = ParseDictAccess(token, afterName);
      
      RequireDictKey(&access, token);
      
      LexerTokenType after = access.next.type;
      
      if(after != TOKEN_OP_ADD && after != TOKEN_OP_SUB && after != TOKEN_OP_MUL && after != TOKEN_OP_DIV) {
        // The entry on its own: it goes in as whatever type it holds
        EmitInstruction(MakeDictInstruction(OP_DICT_FORMAT_ARG, &access, line));
        
        *outNext = access.next;
        
        return VAR_DICT;
      }
      
      // Math on the entry (dict["a"] + 1): a number, like in any expression
      Instruction get = MakeDictInstruction(OP_DICT_GET_NUM, &access, line);
      
      get.valueType = VAR_FLOAT;
      
      EmitInstruction(get);
      
      ExprResult value = {0};
      
      value.next = access.next;
      value.type = VAR_FLOAT;
      value.fromDict = 1;
      
      value = ParseNumericTermTail(value);
      value = ParseNumericExpressionTail(value);
      
      *outNext = value.next;
      type = value.type;
      dictMath = value.fromDict && value.type == VAR_FLOAT;
    } else if(isStringSymbol) {
      StringResult value = ParseStringIdentifier(token, afterName);
      
      EmitPushStringValue(value, line);
      
      *outNext = value.next;
      type = VAR_STR;
    } else if(isBoolSymbol) {
      BoolResult value = ParseBoolIdentifier(token, afterName);
      
      *outNext = value.next;
      type = VAR_BOOL;
    } else {
      ExprResult value = ParseNumericIdentifier(token, afterName);
      
      value = ParseNumericTermTail(value);
      value = ParseNumericExpressionTail(value);
      
      *outNext = value.next;
      type = value.type;
    }
  } else {
    ExprResult value = ParseNumericExpression(token);
    
    *outNext = value.next;
    type = value.type;
  }
  
  // A bare variable/array-element/call reference propagates its own NONE
  // status; anything else (a literal, or a computed expression) is never
  // NONE, exactly matching how OP_PRINT_VALUE decides the same thing.
  int valueEnd = bytecodeCount;
  int isBare = type != VAR_STR && valueEnd > valueStart &&
    (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
     bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
         bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
         bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
  
  Instruction argInstr = {0};
  
  argInstr.opcode = OP_FORMAT_ARG;
  argInstr.valueType = type;
  argInstr.propagateNone = isBare;
  argInstr.dictOp = dictMath;
  argInstr.line = line;
  
  EmitInstruction(argInstr);
  
  return type;
}


// Parses "name(arg1, ...)" for any builtin OTHER than len() (which has its
// own dual compile-time/runtime path -- see ParseLenCall) and int()/float()
// (reserved type keywords, handled in ParseNumericFactor instead). Argument
// count and types are checked against the builtin's signature; arguments
// are collected the same way format()'s are (OP_FORMAT_ARG_BEGIN/ARG), then
// OP_CALL_BUILTIN runs the native implementation and leaves the result on
// the matching stack.
BuiltinCallResult ParseBuiltinCall(int builtinIndex, Token nameToken) {
  BuiltinDef* def = &builtinTable[builtinIndex];
  
  Instruction beginInstr = {0};
  
  beginInstr.opcode = OP_FORMAT_ARG_BEGIN;
  beginInstr.line = nameToken.line;
  
  EmitInstruction(beginInstr);
  
  Token token = LexerNext();
  int allInt = 1;
  
  for(int i = 0; i < def->argCount; i++) {
    if(i > 0) {
      if(token.type != TOKEN_COMMA) {
        CompileError(token.line, "%s() expects %d argument(s)", def->name, def->argCount);
      }
      
      token = LexerNext();
    }
    
    VarType argType;
    
    if(def->argKinds[i] == ARG_DICT) {
      int dictIndex = token.type == TOKEN_IDENTIFIER ? FindSymbol(token.value) : -1;
      
      if(dictIndex == -1 || symbols[dictIndex].type != VAR_DICT) {
        CompileError(token.line, "%s() argument %d must be a dictionary", def->name, i + 1);
      }
      
      DictAccess access = ParseDictAccess(token, LexerNext());
      
      // A whole dictionary, or an entry that holds a dictionary
      DictAccessToRef(&access, nameToken.line);
      
      EmitInstruction(MakeDictInstruction(OP_DICT_REF_ARG, &access, nameToken.line));
      
      token = access.next;
      allInt = 0;
      
      continue;
    }
    
    if(def->argKinds[i] == ARG_ANY) {
      argType = ParseAndEmitFormatArgument(token, &token);
    } else {
      int valueStart = bytecodeCount;
      
      if(def->argKinds[i] == ARG_STR) {
        StringResult value = ParseStringValue(token);
        
        EmitPushStringValue(value, token.line);
        
        token = value.next;
        argType = VAR_STR;
      } else {
        ExprResult value = ParseNumericExpression(token);
        
        token = value.next;
        argType = value.type;
        
        if(def->argKinds[i] == ARG_INT_STRICT && argType != VAR_INT) {
          CompileError(token.line, "%s() argument %d must be an int", def->name, i + 1);
        }
      }
      
      int valueEnd = bytecodeCount;
      int isBare = argType != VAR_STR && valueEnd > valueStart &&
        (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
         bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
         bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
         bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
      
      Instruction argInstr = {0};
      
      argInstr.opcode = OP_FORMAT_ARG;
      argInstr.valueType = argType;
      argInstr.propagateNone = isBare;
      argInstr.line = nameToken.line;
      
      EmitInstruction(argInstr);
    }
    
    allInt = allInt && argType == VAR_INT;
  }
  
  if(token.type != TOKEN_RPAREN) {
    CompileError(token.line, "Expected )");
  }
  
  Instruction callInstr = {0};
  
  callInstr.opcode = OP_CALL_BUILTIN;
  callInstr.builtinId = def->builtinId;
  callInstr.line = nameToken.line;
  
  EmitInstruction(callInstr);
  
  BuiltinCallResult result;
  
  result.next = LexerNext();
  result.type =
    def->returnKind == RET_INT ? VAR_INT :
    def->returnKind == RET_FLOAT ? VAR_FLOAT :
    def->returnKind == RET_STR ? VAR_STR :
    def->returnKind == RET_BOOL ? VAR_BOOL :
    (allInt ? VAR_INT : VAR_FLOAT);
  
  return result;
}

// Shared tail for len(): wraps a single already-resolved string source in
// the same OP_FORMAT_ARG_BEGIN/ARG + OP_CALL_BUILTIN(BUILTIN_LEN) sequence
// ParseBuiltinCall uses, then expects the closing ')'.
ExprResult ParseLenOfString(StringResult value, int line) {
  Instruction beginInstr = {0};
  
  beginInstr.opcode = OP_FORMAT_ARG_BEGIN;
  beginInstr.line = line;
  
  EmitInstruction(beginInstr);
  
  EmitPushStringValue(value, line);
  
  Instruction argInstr = {0};
  
  argInstr.opcode = OP_FORMAT_ARG;
  argInstr.valueType = VAR_STR;
  argInstr.line = line;
  
  EmitInstruction(argInstr);
  
  if(value.next.type != TOKEN_RPAREN) {
    CompileError(value.next.line, "Expected )");
  }
  
  Instruction callInstr = {0};
  
  callInstr.opcode = OP_CALL_BUILTIN;
  callInstr.builtinId = BUILTIN_LEN;
  callInstr.line = line;
  
  EmitInstruction(callInstr);
  
  ExprResult result = {0};
  
  result.next = LexerNext();
  result.type = VAR_INT;
  
  return result;
}

// Parses "len(arg)". A bare array reference (no index), of any element
// type, is already a known size at compile time, so it's resolved directly
// to a constant -- no runtime call needed. Anything else (a string literal,
// a str variable, an indexed str array element, a string-returning call,
// etc.) falls back to measuring the string's actual length at runtime.
// len() of a dictionary: the number of keys it has. len(dict["key"]) is the
// length of the text that entry holds, or the number of keys if it holds a
// dictionary. 'argToken' is the dictionary's name and 'afterArg' the token
// after it.
ExprResult ParseDictLen(Token argToken, Token afterArg, int line) {
  DictAccess access = ParseDictAccess(argToken, afterArg);
  
  if(access.next.type != TOKEN_RPAREN) {
    CompileError(access.next.line, "Expected )");
  }
  
  if(access.hasKey) {
    EmitInstruction(MakeDictInstruction(OP_DICT_LEN_ENTRY, &access, line));
  } else {
    DictAccessToRef(&access, line);
    
    Instruction begin = {0};
    
    begin.opcode = OP_FORMAT_ARG_BEGIN;
    begin.line = line;
    
    EmitInstruction(begin);
    EmitInstruction(MakeDictInstruction(OP_DICT_REF_ARG, &access, line));
    
    Instruction call = {0};
    
    call.opcode = OP_CALL_BUILTIN;
    call.builtinId = BUILTIN_DICT_LEN;
    call.line = line;
    
    EmitInstruction(call);
  }
  
  ExprResult result = {0};
  
  result.next = LexerNext();
  result.type = VAR_INT;
  
  return result;
}

ExprResult ParseLenCall(Token nameToken) {
  Token argToken = LexerNext();
  
  if(argToken.type == TOKEN_IDENTIFIER) {
    int index = FindSymbol(argToken.value);
    
    if(index != -1 && symbols[index].type == VAR_DICT && !symbols[index].isArray) {
      return ParseDictLen(argToken, LexerNext(), nameToken.line);
    }
    
    if(index != -1 && symbols[index].isArray) {
      Token afterArg = LexerNext();
      
      if(afterArg.type != TOKEN_LBRACKET) {
        if(afterArg.type != TOKEN_RPAREN) {
          CompileError(afterArg.line, "Expected )");
        }
        
        Instruction push = {0};
        
        push.opcode = OP_PUSH_NUMBER;
        push.numberValue = symbols[index].arraySize;
        push.line = nameToken.line;
        
        EmitInstruction(push);
        
        ExprResult result = {0};
        
        result.next = LexerNext();
        result.type = VAR_INT;
        
        return result;
      }
      
      if(symbols[index].type == VAR_DICT) {
        return ParseDictLen(argToken, afterArg, nameToken.line);
      }
      
      return ParseLenOfString(ParseStringIdentifier(argToken, afterArg), nameToken.line);
    }
  }
  
  return ParseLenOfString(ParseStringValue(argToken), nameToken.line);
}

// Shared implementation for int()/float()/str() -- their names are reserved
// type keywords, not identifiers, so they're recognized directly at the
// value-parsing level (ParseNumericFactor for int()/float(), ParseStringValue
// for str()) rather than through the generic builtin table. The single
// argument can be str/int/float/bool, auto-detected the same way format()'s
// arguments are. 'keyword' is the token that was already read (used for its
// line number and for the error message if '(' doesn't follow).
Token ParseConversionCall(char* keyword, int builtinId, Token keywordToken) {
  Token afterKeyword = LexerNext();
  
  if(afterKeyword.type != TOKEN_LPAREN) {
    CompileError(keywordToken.line, "Expected ( after %s", keyword);
  }
  
  Instruction beginInstr = {0};
  
  beginInstr.opcode = OP_FORMAT_ARG_BEGIN;
  beginInstr.line = keywordToken.line;
  
  EmitInstruction(beginInstr);
  
  Token argToken = LexerNext();
  Token next;
  
  ParseAndEmitFormatArgument(argToken, &next);
  
  if(next.type != TOKEN_RPAREN) {
    CompileError(next.line, "Expected )");
  }
  
  Instruction callInstr = {0};
  
  callInstr.opcode = OP_CALL_BUILTIN;
  callInstr.builtinId = builtinId;
  callInstr.line = keywordToken.line;
  
  EmitInstruction(callInstr);
  
  return LexerNext();
}
// Parses ", arg1, arg2, ..." (comma-separated format arguments) following a
// format string that's already been read, emitting OP_FORMAT_ARG_BEGIN, one
// evaluate+OP_FORMAT_ARG pair per argument, and finally OP_FORMAT_STRING
// (which resolves the format string itself and leaves the built string on
// top of the string stack, exactly like a string-returning function call).
// Shared by format(...) and the print/input inline format sugar ("%s", arg).
// 'terminator' is the token type that ends the argument list -- ')' for
// format(...), ';' for the print/input sugar. Returns the token right after
// the terminator.
Token EmitFormatArgsAndBuild(Token fmtToken, StringResult fmtValue, LexerTokenType terminator) {
  // Specifier list known at compile time, only when the format string is a
  // literal written right here -- NULL means "not known, check at runtime".
  char* knownSpecifiers = NULL;
  int knownSpecifierCount = 0;
  
  if(fmtToken.type == TOKEN_LIT_STRING) {
    int cap = 8;
    knownSpecifiers = malloc((size_t) cap);

    if(knownSpecifiers == NULL) {
      ParserOutOfMemory();
    }
    
    for(int i = 0; fmtToken.value[i] != '\0'; i++) {
      if(fmtToken.value[i] == '%' && fmtToken.value[i + 1] == '%') {
        i++;
        continue;
      }
      
      if(fmtToken.value[i] == '%' &&
         (fmtToken.value[i + 1] == 's' || fmtToken.value[i + 1] == 'd' ||
          fmtToken.value[i + 1] == 'f' || fmtToken.value[i + 1] == 'b')) {
        if(knownSpecifierCount >= cap) {
          int newCap = cap * 2;
          char* newSpecifiers = realloc(knownSpecifiers, (size_t) newCap);

          if(newSpecifiers == NULL) {
            free(knownSpecifiers);
            ParserOutOfMemory();
          }

          cap = newCap;
          knownSpecifiers = newSpecifiers;
        }
        
        knownSpecifiers[knownSpecifierCount++] = fmtToken.value[i + 1];
        i++;
      }
    }
  }
  
  Instruction beginInstr = {0};
  
  beginInstr.opcode = OP_FORMAT_ARG_BEGIN;
  beginInstr.line = fmtToken.line;
  
  EmitInstruction(beginInstr);
  
  Token token = fmtValue.next;
  int argCount = 0;
  
  while(token.type == TOKEN_COMMA) {
    Token argToken = LexerNext();
    
    VarType argType = ParseAndEmitFormatArgument(argToken, &token);
    
    if(knownSpecifiers != NULL && argCount < knownSpecifierCount) {
      char specifier = knownSpecifiers[argCount];
      int ok =
        argType == VAR_DICT ||
        (specifier == 's' && argType == VAR_STR) ||
        (specifier == 'b' && argType == VAR_BOOL) ||
        ((specifier == 'd' || specifier == 'f') && (argType == VAR_INT || argType == VAR_FLOAT));
      
      if(!ok) {
        CompileError(argToken.line, "format argument %d does not match its %%%c specifier", argCount + 1, specifier);
      }
    }
    
    argCount++;
  }
  
  if(token.type != terminator) {
    CompileError(token.line, terminator == TOKEN_RPAREN ? "Expected )" : "Expected ;");
  }
  
  if(knownSpecifiers != NULL && argCount != knownSpecifierCount) {
    CompileError(token.line, "format string uses %d argument(s) but %d were given", knownSpecifierCount, argCount);
  }
  
  free(knownSpecifiers);
  
  Instruction formatInstr = {0};
  
  formatInstr.opcode = OP_FORMAT_STRING;
  formatInstr.line = fmtToken.line;
  formatInstr.storeNone = fmtValue.isNoneLiteral;
  formatInstr.srcVarIndex = fmtValue.srcVarIndex;
  formatInstr.srcIsArray = fmtValue.srcIsArray;
  formatInstr.srcIsLocal = fmtValue.srcIsLocal;
  formatInstr.sourceFromArgStack = fmtValue.sourceFromArgStack;
  formatInstr.sourceFromReturnedArrIndex = fmtValue.sourceFromReturnedArrIndex;
  formatInstr.stringLiteral = fmtValue.literal;
  
  EmitInstruction(formatInstr);
  
  return LexerNext();
}

// Parses "format(fmtExpr, arg1, arg2, ...)". fmtExpr is resolved the same
// way any other string source is (literal, variable, input, a nested
// format(), or a string-returning function call); each following argument
// can be str/int/float/bool and is matched, in order, against the
// %s/%d/%f/%b specifiers found in the format string. When the format string
// is a plain literal, its specifier count and types are checked right here
// at compile time; otherwise (a variable/call whose text isn't known until
// the program runs), that same checking happens at runtime instead -- see
// OP_FORMAT_STRING.
StringResult ParseFormatCall(Token formatToken) {
  Token afterFormat = LexerNext();
  
  if(afterFormat.type != TOKEN_LPAREN) {
    CompileError(formatToken.line, "Expected ( after format");
  }
  
  Token fmtToken = LexerNext();
  StringResult fmtValue = ParseStringValue(fmtToken);
  
  Token next = EmitFormatArgsAndBuild(fmtToken, fmtValue, TOKEN_RPAREN);
  
  StringResult result = {0};
  
  result.next = next;
  result.srcVarIndex = -1;
  result.sourceFromArgStack = 1;
  
  return result;
}

// Parses 'input "<fmt>", var1, var2, ...;' -- the scan-style counterpart to
// print's format sugar. Reads one line from stdin, splits it into
// whitespace-delimited tokens, and assigns one per %s/%d/%f/%b specifier
// (in order) into the matching destination variable, converted per its
// specifier. A destination with no token left to fill it becomes NONE,
// matching how a declared-but-unassigned variable behaves everywhere else.
// Since this form always starts from a literal (the caller only reaches
// here after seeing one), the specifier count and each destination
// variable's type are checked here at compile time. Destinations must be
// plain scalar variables, not array elements.
Token ParseScanInputStatement(Token fmtToken) {
  int specifierCount = 0;
  char* specifiers = malloc(strlen(fmtToken.value) + 1);

  if(specifiers == NULL) {
    ParserOutOfMemory();
  }
  
  for(int i = 0; fmtToken.value[i] != '\0'; i++) {
    if(fmtToken.value[i] == '%' && fmtToken.value[i + 1] == '%') {
      i++;
      continue;
    }
    
    if(fmtToken.value[i] == '%' &&
       (fmtToken.value[i + 1] == 's' || fmtToken.value[i + 1] == 'd' ||
        fmtToken.value[i + 1] == 'f' || fmtToken.value[i + 1] == 'b')) {
      specifiers[specifierCount++] = fmtToken.value[i + 1];
      i++;
    }
  }
  
  int varCapacity = 8;
  int varCount = 0;
  int* varIndex = malloc((size_t) varCapacity * sizeof(int));
  int* varIsLocal = malloc((size_t) varCapacity * sizeof(int));

  if(varIndex == NULL || varIsLocal == NULL) {
    free(specifiers);
    free(varIndex);
    free(varIsLocal);
    ParserOutOfMemory();
  }
  
  Token token = LexerNext();
  
  while(1) {
    if(token.type == TOKEN_ERROR) {
      free(specifiers);
      free(varIndex);
      free(varIsLocal);
      CompileError(token.line, "%s", token.value);
    }

    if(token.type != TOKEN_IDENTIFIER) {
      free(specifiers);
      free(varIndex);
      free(varIsLocal);
      CompileError(token.line, "Expected a variable name");
    }
    
    int index = FindSymbol(token.value);
    
    if(index == -1) {
      free(specifiers);
      free(varIndex);
      free(varIsLocal);
      CompileError(token.line, "Undefined symbol \"%s\"", token.value);
    }
    
    if(symbols[index].isArray) {
      free(specifiers);
      free(varIndex);
      free(varIsLocal);
      CompileError(token.line, "Variable '%s' is an array; input with a format string can only fill plain variables", token.value);
    }
    
    if(varCount < specifierCount) {
      char specifier = specifiers[varCount];
      VarType type = symbols[index].type;
      int ok =
        (specifier == 's' && type == VAR_STR) ||
        (specifier == 'b' && type == VAR_BOOL) ||
        ((specifier == 'd' || specifier == 'f') && (type == VAR_INT || type == VAR_FLOAT));
      
      if(!ok) {
        free(specifiers);
        free(varIndex);
        free(varIsLocal);
        CompileError(token.line, "Variable '%s' does not match its %%%c specifier", token.value, specifier);
      }
    }
    
    if(varCount >= varCapacity) {
      int newCapacity = varCapacity * 2;
      int* newVarIndex = realloc(varIndex, (size_t) newCapacity * sizeof(int));
      int* newVarIsLocal = realloc(varIsLocal, (size_t) newCapacity * sizeof(int));

      if(newVarIndex == NULL || newVarIsLocal == NULL) {
        free(specifiers);
        free(newVarIndex ? newVarIndex : varIndex);
        free(newVarIsLocal ? newVarIsLocal : varIsLocal);
        ParserOutOfMemory();
      }

      varCapacity = newCapacity;
      varIndex = newVarIndex;
      varIsLocal = newVarIsLocal;
    }
    
    varIndex[varCount] = index;
    varIsLocal[varCount] = symbols[index].isLocal;
    varCount++;
    
    Token afterName = LexerNext();
    
    if(afterName.type == TOKEN_COMMA) {
      token = LexerNext();
      continue;
    }
    
    token = afterName;
    break;
  }
  
  if(token.type != TOKEN_SEMICOLON) {
    CompileError(token.line, "Expected ;");
  }
  
  if(varCount != specifierCount) {
    CompileError(token.line, "Format string uses %d specifier(s) but %d variable(s) were given", specifierCount, varCount);
  }
  
  free(specifiers);
  
  Instruction scanInstr = {0};
  
  scanInstr.opcode = OP_SCAN_STRING;
  scanInstr.line = fmtToken.line;
  scanInstr.srcVarIndex = -1;
  scanInstr.stringLiteral = fmtToken.value;
  scanInstr.scanVarIndex = varIndex;
  scanInstr.scanVarIsLocal = varIsLocal;
  scanInstr.scanVarCount = varCount;
  
  EmitInstruction(scanInstr);
  
  return LexerNext();
}

// Parses a comma-separated list of plain (non-array) destination variables
// -- shared by sscanf() and split(). 'specifiers', if not NULL, is checked
// against each variable's type the same way ParseScanInputStatement does;
// pass NULL when there's no format string to check against (split() always
// fills str variables, so it doesn't need this). Returns the token right
// after the last variable name (a ',' still pending is left for the caller
// -- this only stops at ')').
Token ParseScanDestinationList(char* label, char* specifiers, int specifierCount,
    int** outVarIndex, int** outVarIsLocal, int* outVarCount) {
  int varCapacity = 8;
  int varCount = 0;
  int* varIndex = malloc((size_t) varCapacity * sizeof(int));
  int* varIsLocal = malloc((size_t) varCapacity * sizeof(int));

  if(varIndex == NULL || varIsLocal == NULL) {
    free(varIndex);
    free(varIsLocal);
    ParserOutOfMemory();
  }
  
  Token token = LexerNext();
  
  while(1) {
    if(token.type == TOKEN_ERROR) {
      free(varIndex);
      free(varIsLocal);
      CompileError(token.line, "%s", token.value);
    }

    if(token.type != TOKEN_IDENTIFIER) {
      free(varIndex);
      free(varIsLocal);
      CompileError(token.line, "Expected a variable name");
    }
    
    int index = FindSymbol(token.value);
    
    if(index == -1) {
      free(varIndex);
      free(varIsLocal);
      CompileError(token.line, "Undefined symbol \"%s\"", token.value);
    }
    
    if(symbols[index].isArray) {
      free(varIndex);
      free(varIsLocal);
      CompileError(token.line, "Variable '%s' is an array; %s can only fill plain variables", token.value, label);
    }
    
    if(specifiers != NULL) {
      if(varCount < specifierCount) {
        char specifier = specifiers[varCount];
        VarType type = symbols[index].type;
        int ok =
          (specifier == 's' && type == VAR_STR) ||
          (specifier == 'b' && type == VAR_BOOL) ||
          ((specifier == 'd' || specifier == 'f') && (type == VAR_INT || type == VAR_FLOAT));
        
        if(!ok) {
          free(varIndex);
          free(varIsLocal);
          CompileError(token.line, "Variable '%s' does not match its %%%c specifier", token.value, specifier);
        }
      }
    } else if(symbols[index].type != VAR_STR) {
      free(varIndex);
      free(varIsLocal);
      CompileError(token.line, "Variable '%s' is not a string; %s always fills string variables", token.value, label);
    }
    
    if(varCount >= varCapacity) {
      int newCapacity = varCapacity * 2;
      int* newVarIndex = realloc(varIndex, (size_t) newCapacity * sizeof(int));
      int* newVarIsLocal = realloc(varIsLocal, (size_t) newCapacity * sizeof(int));

      if(newVarIndex == NULL || newVarIsLocal == NULL) {
        free(newVarIndex ? newVarIndex : varIndex);
        free(newVarIsLocal ? newVarIsLocal : varIsLocal);
        ParserOutOfMemory();
      }

      varCapacity = newCapacity;
      varIndex = newVarIndex;
      varIsLocal = newVarIsLocal;
    }
    
    varIndex[varCount] = index;
    varIsLocal[varCount] = symbols[index].isLocal;
    varCount++;
    
    Token afterName = LexerNext();
    
    if(afterName.type == TOKEN_COMMA) {
      token = LexerNext();
      continue;
    }
    
    token = afterName;
    break;
  }
  
  *outVarIndex = varIndex;
  *outVarIsLocal = varIsLocal;
  *outVarCount = varCount;
  
  return token;
}

// Extracts the %s/%d/%f/%b specifiers from a literal format string, in
// order, into a freshly allocated buffer -- shared by input's scan sugar
// and sscanf().
char* ExtractSpecifiers(char* fmtText, int* outCount) {
  char* specifiers = malloc(strlen(fmtText) + 1);
  int count = 0;

  if(specifiers == NULL) {
    ParserOutOfMemory();
  }
  
  for(int i = 0; fmtText[i] != '\0'; i++) {
    if(fmtText[i] == '%' && fmtText[i + 1] == '%') {
      i++;
      continue;
    }
    
    if(fmtText[i] == '%' &&
       (fmtText[i + 1] == 's' || fmtText[i + 1] == 'd' || fmtText[i + 1] == 'f' || fmtText[i + 1] == 'b')) {
      specifiers[count++] = fmtText[i + 1];
      i++;
    }
  }
  
  *outCount = count;
  return specifiers;
}

// Parses "sscanf(source, "<fmt>", var1, var2, ...)" -- like input's scan
// sugar, but the text to parse is a string expression (literal, variable,
// another call) rather than a line read from stdin. The format string
// itself must still be a literal, so its specifiers and the variable count
// can be checked here at compile time.
Token ParseSscanfStatement(Token nameToken) {
  Token sourceToken = LexerNext();
  StringResult source = ParseStringValue(sourceToken);
  
  if(source.next.type != TOKEN_COMMA) {
    CompileError(source.next.line, "Expected , after sscanf's source string");
  }
  
  Token fmtToken = LexerNext();
  
  if(fmtToken.type != TOKEN_LIT_STRING) {
    CompileError(fmtToken.line, "sscanf()'s format string must be a literal");
  }
  
  int specifierCount = 0;
  char* specifiers = ExtractSpecifiers(fmtToken.value, &specifierCount);
  
  Token afterFmt = LexerNext();
  
  if(afterFmt.type != TOKEN_COMMA) {
    CompileError(afterFmt.line, "Expected , after sscanf's format string");
  }
  
  int* varIndex;
  int* varIsLocal;
  int varCount;
  
  Token token = ParseScanDestinationList("sscanf()", specifiers, specifierCount, &varIndex, &varIsLocal, &varCount);
  
  if(token.type != TOKEN_RPAREN) {
    CompileError(token.line, "Expected )");
  }
  
  Token afterParen = LexerNext();
  
  if(afterParen.type != TOKEN_SEMICOLON) {
    CompileError(afterParen.line, "Expected ;");
  }
  
  if(varCount != specifierCount) {
    CompileError(nameToken.line, "Format string uses %d specifier(s) but %d variable(s) were given", specifierCount, varCount);
  }
  
  free(specifiers);
  
  Instruction scanInstr = {0};
  
  scanInstr.opcode = OP_SSCANF;
  scanInstr.line = nameToken.line;
  scanInstr.storeNone = source.isNoneLiteral;
  scanInstr.srcVarIndex = source.srcVarIndex;
  scanInstr.srcIsArray = source.srcIsArray;
  scanInstr.srcIsLocal = source.srcIsLocal;
  scanInstr.sourceFromArgStack = source.sourceFromArgStack;
  scanInstr.sourceFromReturnedArrIndex = source.sourceFromReturnedArrIndex;
  scanInstr.stringLiteral = source.literal;
  scanInstr.scanFormat = fmtToken.value;
  scanInstr.scanVarIndex = varIndex;
  scanInstr.scanVarIsLocal = varIsLocal;
  scanInstr.scanVarCount = varCount;
  
  EmitInstruction(scanInstr);
  
  return LexerNext();
}

// Parses "split(source, var1, var2, ...)" -- splits 'source' on whitespace
// into var1, var2, ... (always strings), discarding any extra pieces beyond
// however many variables were given, and leaving a variable NONE if there
// weren't enough pieces to fill it.
Token ParseSplitStatement(Token nameToken) {
  Token sourceToken = LexerNext();
  StringResult source = ParseStringValue(sourceToken);
  
  if(source.next.type != TOKEN_COMMA) {
    CompileError(source.next.line, "Expected , after split()'s source string");
  }
  
  int* varIndex;
  int* varIsLocal;
  int varCount;
  
  Token token = ParseScanDestinationList("split()", NULL, 0, &varIndex, &varIsLocal, &varCount);
  
  if(token.type != TOKEN_RPAREN) {
    CompileError(token.line, "Expected )");
  }
  
  Token afterParen = LexerNext();
  
  if(afterParen.type != TOKEN_SEMICOLON) {
    CompileError(afterParen.line, "Expected ;");
  }
  
  Instruction splitInstr = {0};
  
  splitInstr.opcode = OP_SPLIT;
  splitInstr.line = nameToken.line;
  splitInstr.storeNone = source.isNoneLiteral;
  splitInstr.srcVarIndex = source.srcVarIndex;
  splitInstr.srcIsArray = source.srcIsArray;
  splitInstr.srcIsLocal = source.srcIsLocal;
  splitInstr.sourceFromArgStack = source.sourceFromArgStack;
  splitInstr.sourceFromReturnedArrIndex = source.sourceFromReturnedArrIndex;
  splitInstr.stringLiteral = source.literal;
  splitInstr.scanVarIndex = varIndex;
  splitInstr.scanVarIsLocal = varIsLocal;
  splitInstr.scanVarCount = varCount;
  
  EmitInstruction(splitInstr);
  
  return LexerNext();
}

// General string comparison for anything OTHER than a plain string variable
// on the left (that narrower, older case stays in ParseComparison below,
// untouched): a literal, a call to a string-returning function, or an
// 'input' expression, compared against == or != and any of literal /
// variable / function call / input / NONE on the right.
CondResult ParseGeneralStringComparison(Token token) {
  StringResult lhs = ParseStringValue(token);
  
  EmitPushStringValue(lhs, token.line);
  
  Token afterLhs = lhs.next;
  
  if(afterLhs.type != TOKEN_OP_EQ && afterLhs.type != TOKEN_OP_NE) {
    CompileError(afterLhs.line, "Strings can only be compared with == or !=");
  }
  
  LexerTokenType op = afterLhs.type;
  int opLine = afterLhs.line;
  
  Token rhsToken = LexerNext();
  
  CondResult result = {0};
  
  result.type = VAR_BOOL;
  
  if(rhsToken.type == TOKEN_KW_NONE) {
    Instruction checkNone = {0};
    
    checkNone.opcode = (op == TOKEN_OP_EQ) ? OP_STR_VALUE_IS_NONE : OP_STR_VALUE_IS_NOT_NONE;
    checkNone.line = opLine;
    
    EmitInstruction(checkNone);
    
    result.next = LexerNext();
    
    return result;
  }
  
  StringResult rhs = ParseStringValue(rhsToken);
  
  EmitPushStringValue(rhs, opLine);
  
  Instruction cmp = {0};
  
  cmp.opcode = (op == TOKEN_OP_EQ) ? OP_CMP_STR_EQ : OP_CMP_STR_NE;
  cmp.line = opLine;
  
  EmitInstruction(cmp);
  
  result.next = rhs.next;
  
  return result;
}

// Parse an optional comparison: operand (comparison_op operand)?
CondResult ParseComparison(Token token) {
  // A plain string variable (or one of its array elements) on the left.
  // "== NONE" / "!= NONE" keeps using the original, narrower mechanism that
  // reads the variable's own NONE flag directly; anything else on the right
  // (a literal, another variable, a function call, or input) falls through
  // to the same general string-value comparison used below.
  if(token.type == TOKEN_IDENTIFIER) {
    int strIndex = FindSymbol(token.value);
    
    if(strIndex != -1 && symbols[strIndex].type == VAR_DICT) {
      return ParseDictComparison(token);
    }
    
    if(strIndex != -1 && symbols[strIndex].type == VAR_STR) {
      Token afterName = LexerNext();
      Token afterIndex = ParseArrayIndex(strIndex, token, afterName);
      
      if(afterIndex.type != TOKEN_OP_EQ && afterIndex.type != TOKEN_OP_NE) {
        CompileError(token.line, "String variable '%s' can only be compared with == or !=", token.value);
      }
      
      LexerTokenType op = afterIndex.type;
      int opLine = afterIndex.line;
      
      Token rhs = LexerNext();
      
      if(rhs.type == TOKEN_KW_NONE) {
        Instruction instruction = {0};
        
        instruction.opcode = (op == TOKEN_OP_EQ) ? OP_STR_IS_NONE : OP_STR_IS_NOT_NONE;
        instruction.varIndex = strIndex;
        instruction.isLocal = symbols[strIndex].isLocal;
        instruction.destIsArray = symbols[strIndex].isArray;
        instruction.line = token.line;
        
        EmitInstruction(instruction);
        
        CondResult result = {0};
        
        result.type = VAR_BOOL;
        result.next = LexerNext();
        
        return result;
      }
      
      // Compared against something other than NONE: a literal, another
      // variable, a function call, or input. Push this variable's value the
      // same general way any other string source would be pushed, then
      // reuse the same comparison machinery as ParseGeneralStringComparison.
      Instruction pushLhs = {0};
      
      pushLhs.opcode = OP_PUSH_STRING_VALUE;
      pushLhs.srcVarIndex = strIndex;
      pushLhs.srcIsArray = symbols[strIndex].isArray;
      pushLhs.srcIsLocal = symbols[strIndex].isLocal;
      pushLhs.line = token.line;
      
      EmitInstruction(pushLhs);
      
      StringResult rhsValue = ParseStringValue(rhs);
      
      EmitPushStringValue(rhsValue, opLine);
      
      Instruction cmp = {0};
      
      cmp.opcode = (op == TOKEN_OP_EQ) ? OP_CMP_STR_EQ : OP_CMP_STR_NE;
      cmp.line = opLine;
      
      EmitInstruction(cmp);
      
      CondResult result = {0};
      
      result.type = VAR_BOOL;
      result.next = rhsValue.next;
      
      return result;
    }
  }
  
  // Something else that looks like a string value on the left: a literal,
  // input, or a call to a string-returning function.
  if(LooksLikeGeneralStringValue(token)) {
    return ParseGeneralStringComparison(token);
  }
  
  int leftStart = bytecodeCount;
  CondResult left = ParseConditionOperand(token);
  int leftEnd = bytecodeCount;
  
  return ParseComparisonTail(left, leftStart, leftEnd);
}

// Parse 'not' prefixes (higher precedence than 'and', binds to one comparison).
// Chains like 'not not x' are allowed by recursing on itself.
CondResult ParseNotExpr(Token token) {
  if(token.type == TOKEN_KW_NOT) {
    CondResult inner = ParseNotExpr(LexerNext());
    
    Instruction instruction = {0};
    
    instruction.opcode = OP_NOT;
    instruction.line = token.line;
    
    EmitInstruction(instruction);
    
    inner.type = VAR_BOOL;
    
    return inner;
  }
  
  return ParseComparison(token);
}

// Continue parsing any trailing 'and' chain, given an already-parsed leading
// operand. Split out from ParseAndExpr for the same reason as ParseComparisonTail.
CondResult ParseAndExprTail(CondResult left) {
  while(left.next.type == TOKEN_KW_AND) {
    CondResult right = ParseNotExpr(LexerNext());
    
    Instruction instruction = {0};
    
    instruction.opcode = OP_AND;
    
    EmitInstruction(instruction);
    
    left.type = VAR_BOOL;
    left.next = right.next;
  }
  
  return left;
}

// Parse 'and' chains (higher precedence than 'or')
CondResult ParseAndExpr(Token token) {
  return ParseAndExprTail(ParseNotExpr(token));
}

// Continue parsing any trailing 'or' chain, given an already-parsed leading
// operand (which must already have run through any 'and' chain of its own).
// Split out from ParseOrExpr for the same reason as ParseComparisonTail.
CondResult ParseOrExprTail(CondResult left) {
  while(left.next.type == TOKEN_KW_OR) {
    CondResult right = ParseAndExpr(LexerNext());
    
    Instruction instruction = {0};
    
    instruction.opcode = OP_OR;
    
    EmitInstruction(instruction);
    
    left.type = VAR_BOOL;
    left.next = right.next;
  }
  
  return left;
}

// Parse 'or' chains (lower precedence than 'and')
CondResult ParseOrExpr(Token token) {
  return ParseOrExprTail(ParseAndExpr(token));
}

// Parse the body of an if / else if / else clause. 'token' is the first token
// after the '='. 'parentColumn' is the column of the if/else keyword that owns
// this body. 'headerLine' is the source line of the '=' that opened this body.
//
// The body may start inline (same line as '=') and/or continue on following
// lines indented deeper than parentColumn, in any combination and in any order.
// A statement is considered part of the body as long as it is either on the
// same source line as the previous statement in the body, or indented deeper
// than parentColumn. The body ends at EOF, at 'else', or at the first token
// that satisfies neither condition. An empty body (nothing follows) is a no-op.
Token ParseBlock(Token token, int parentColumn, int headerLine) {
  if(token.type == TOKEN_EOF || token.type == TOKEN_KW_ELSE) {
    return token;
  }
  
  if(token.line != headerLine && token.column <= parentColumn) {
    // Nothing on the header line, and the next line isn't indented either
    return token;
  }
  
  int lastLine = token.line;
  
  token = ParseStatement(token);
  
  while(token.type != TOKEN_EOF && token.type != TOKEN_KW_ELSE &&
        (token.line == lastLine || token.column > parentColumn)) {
    lastLine = token.line;
    
    token = ParseStatement(token);
  }
  
  return token;
}

// Parse an if statement, including any chained 'else if' / trailing 'else'.
// 'chainColumn' is the column of the very first 'if' in the chain; a following
// 'else' only belongs to this chain if its column matches exactly.
Token ParseIfStatement(int chainColumn) {
  Token lparen = LexerNext();
  
  if(lparen.type != TOKEN_LPAREN) {
    CompileError(lparen.line, "Expected (");
  }
  
  CondResult condition = ParseOrExpr(LexerNext());
  
  if(condition.next.type != TOKEN_RPAREN) {
    CompileError(condition.next.line, "Expected )");
  }
  
  Token assign = LexerNext();
  
  if(assign.type != TOKEN_OP_ASSIGN) {
    CompileError(assign.line, "Expected =");
  }
  
  // Placeholder jump, patched below once we know where the false branch starts
  Instruction jumpIfFalse = {0};
  
  jumpIfFalse.opcode = OP_JUMP_IF_FALSE;
  
  int jumpIfFalseIndex = EmitInstruction(jumpIfFalse);
  
  Token afterBlock;
  
  PushScope(assign.line);
  afterBlock = ParseBlock(LexerNext(), chainColumn, assign.line);
  PopScope();
  
  // Check for a matching else / else if at the same column as this chain
  if(afterBlock.type == TOKEN_KW_ELSE && afterBlock.column == chainColumn) {
    // Skip the false branch once the true branch finishes running
    Instruction jumpEnd = {0};
    
    jumpEnd.opcode = OP_JUMP;
    
    int jumpEndIndex = EmitInstruction(jumpEnd);
    
    // False branch starts here
    bytecode[jumpIfFalseIndex].jumpTarget = bytecodeCount;
    
    Token afterElse = LexerNext();
    
    if(afterElse.type == TOKEN_KW_IF) {
      afterBlock = ParseIfStatement(chainColumn);
    } else {
      if(afterElse.type != TOKEN_OP_ASSIGN) {
        CompileError(afterElse.line, "Expected =");
      }
      
      PushScope(afterElse.line);
      afterBlock = ParseBlock(LexerNext(), chainColumn, afterElse.line);
      PopScope();
    }
    
    bytecode[jumpEndIndex].jumpTarget = bytecodeCount;
  } else {
    // No else, false branch is simply whatever comes after this if
    bytecode[jumpIfFalseIndex].jumpTarget = bytecodeCount;
  }
  
  return afterBlock;
}

// Parse a while statement: while(condition) = body. Structured just like an
// if statement, except the body jumps back to re-check the condition instead
// of continuing past it.
Token ParseWhileStatement(Token whileToken) {
  int loopColumn = whileToken.column;
  
  Token lparen = LexerNext();
  
  if(lparen.type != TOKEN_LPAREN) {
    CompileError(lparen.line, "Expected (");
  }
  
  int loopStart = bytecodeCount;
  
  CondResult condition = ParseOrExpr(LexerNext());
  
  if(condition.next.type != TOKEN_RPAREN) {
    CompileError(condition.next.line, "Expected )");
  }
  
  Token assign = LexerNext();
  
  if(assign.type != TOKEN_OP_ASSIGN) {
    CompileError(assign.line, "Expected =");
  }
  
  Instruction jumpIfFalse = {0};
  
  jumpIfFalse.opcode = OP_JUMP_IF_FALSE;
  
  int jumpIfFalseIndex = EmitInstruction(jumpIfFalse);
  
  PushScope(assign.line);
  Token afterBlock = ParseBlock(LexerNext(), loopColumn, assign.line);
  PopScope();
  
  Instruction jumpBack = {0};
  
  jumpBack.opcode = OP_JUMP;
  jumpBack.jumpTarget = loopStart;
  
  EmitInstruction(jumpBack);
  
  bytecode[jumpIfFalseIndex].jumpTarget = bytecodeCount;
  
  return afterBlock;
}

// Parse a C-style for statement: for(init; condition; increment) = body.
// Any of the three clauses may be left empty (an empty condition behaves as
// always-true). The clauses are laid out in source order (init, condition,
// increment, body), but executed as init, then repeatedly condition/body/
// increment; a pair of unconditional jumps redirects the flow around the
// increment on the way into the loop, and back through it at the end of
// each iteration, so nothing needs to be parsed out of order or duplicated.
Token ParseForStatement(Token forToken) {
  int loopColumn = forToken.column;
  
  Token lparen = LexerNext();
  
  if(lparen.type != TOKEN_LPAREN) {
    CompileError(lparen.line, "Expected (");
  }
  
  // The whole for-statement (init, condition, increment, body) shares one
  // scope, so a counter declared in the init clause stays visible throughout
  // and disappears once the loop ends -- same as for(int i...) in C-like languages.
  PushScope(forToken.line);
  
  // Init clause (optional)
  Token afterInit = LexerNext();
  
  if(afterInit.type != TOKEN_SEMICOLON) {
    afterInit = ParseStatement(afterInit);
  } else {
    afterInit = LexerNext();
  }
  
  // Condition clause (optional, empty means always-true)
  int loopStart = bytecodeCount;
  int hasCondition = afterInit.type != TOKEN_SEMICOLON;
  
  Token afterCond;
  
  if(hasCondition) {
    CondResult condition = ParseOrExpr(afterInit);
    
    if(condition.next.type != TOKEN_SEMICOLON) {
      CompileError(condition.next.line, "Expected ;");
    }
    
    afterCond = LexerNext();
  } else {
    afterCond = LexerNext();
  }
  
  Instruction jumpIfFalse = {0};
  int jumpIfFalseIndex = -1;
  
  if(hasCondition) {
    jumpIfFalse.opcode = OP_JUMP_IF_FALSE;
    jumpIfFalseIndex = EmitInstruction(jumpIfFalse);
  }
  
  Instruction skipIncrement = {0};
  
  skipIncrement.opcode = OP_JUMP;
  
  int skipIncrementIndex = EmitInstruction(skipIncrement);
  
  // Increment clause (optional), laid out here so the loop body can jump
  // back to it at the end of every iteration
  int incrementStart = bytecodeCount;
  
  if(afterCond.type != TOKEN_RPAREN) {
    afterCond = ParseIdentifierStatement(afterCond, TOKEN_RPAREN);
  } else {
    afterCond = LexerNext();
  }
  
  Instruction jumpToStart = {0};
  
  jumpToStart.opcode = OP_JUMP;
  jumpToStart.jumpTarget = loopStart;
  
  EmitInstruction(jumpToStart);
  
  // Body starts here; the very first pass jumps straight to it, skipping increment
  int bodyStart = bytecodeCount;
  
  bytecode[skipIncrementIndex].jumpTarget = bodyStart;
  
  if(afterCond.type != TOKEN_OP_ASSIGN) {
    CompileError(afterCond.line, "Expected =");
  }
  
  Token afterBlock = ParseBlock(LexerNext(), loopColumn, afterCond.line);
  
  Instruction jumpToIncrement = {0};
  
  jumpToIncrement.opcode = OP_JUMP;
  jumpToIncrement.jumpTarget = incrementStart;
  
  EmitInstruction(jumpToIncrement);
  
  if(hasCondition) {
    bytecode[jumpIfFalseIndex].jumpTarget = bytecodeCount;
  }
  
  PopScope();
  
  return afterBlock;
}

// Emit bytecode to parse one value and store it into an array element, assuming
// the destination index has already been pushed onto the stack by the caller
// immediately before this call. Used by both the list and broadcast forms of
// an array initializer, reusing the same per-element store opcodes as a normal
// 'arr[i] = value;' statement. Returns the lookahead token after the value.
Token EmitElementStore(VarType varType, int varIndex, int destIsLocal, Token valueToken) {
  if(varType == VAR_STR) {
    StringResult value = ParseStringValue(valueToken);
    
    Instruction store = {0};
    
    store.opcode = OP_STORE_STR;
    store.varIndex = varIndex;
    store.isLocal = destIsLocal;
    store.destIsArray = 1;
    store.storeNone = value.isNoneLiteral;
    store.srcVarIndex = value.srcVarIndex;
    store.srcIsArray = value.srcIsArray;
    store.srcIsLocal = value.srcIsLocal;
    store.sourceFromArgStack = value.sourceFromArgStack;
    store.sourceFromReturnedArrIndex = value.sourceFromReturnedArrIndex;
    store.line = valueToken.line;
    
    store.stringLiteral = value.literal;
    
    EmitInstruction(store);
    
    return value.next;
  }
  
  if(varType == VAR_BOOL) {
    BoolResult value = ParseBoolValue(valueToken);
    
    Instruction store = {0};
    
    store.opcode = OP_STORE_ARR;
    store.varIndex = varIndex;
    store.isLocal = destIsLocal;
    store.storeNone = value.isNoneLiteral;
    store.line = valueToken.line;
    
    EmitInstruction(store);
    
    return value.next;
  }
  
  // int or float
  if(valueToken.type == TOKEN_KW_NONE) {
    Instruction store = {0};
    
    store.opcode = OP_STORE_ARR;
    store.varIndex = varIndex;
    store.isLocal = destIsLocal;
    store.storeNone = 1;
    store.line = valueToken.line;
    
    EmitInstruction(store);
    
    return LexerNext();
  }
  
  ExprResult result = ParseNumericExpression(valueToken);
  
  if(varType == VAR_INT) {
  
    AdaptDictReadToInt(&result);
  
  }
  
  if(varType == VAR_INT && result.type == VAR_FLOAT) {
    CompileError(valueToken.line, "Cannot assign float value to int array element");
  }
  
  Instruction store = {0};
  
  store.opcode = OP_STORE_ARR;
  store.varIndex = varIndex;
  store.isLocal = destIsLocal;
  store.line = valueToken.line;
  
  EmitInstruction(store);
  
  return result.next;
}

// Emit "push elementIndex" followed by EmitElementStore, for one list item.
Token EmitArrayElementStore(VarType varType, int varIndex, int destIsLocal, int elementIndex, Token valueToken) {
  Instruction pushIdx = {0};
  
  pushIdx.opcode = OP_PUSH_NUMBER;
  pushIdx.numberValue = elementIndex;
  
  EmitInstruction(pushIdx);
  
  return EmitElementStore(varType, varIndex, destIsLocal, valueToken);
}

// Parse a number token as a positive size (for array size or string size),
// safely detecting overflow instead of relying on atoi's undefined behavior
// on out-of-range input. Stops the program with a clear error on failure.
int ParsePositiveSize(Token sizeToken, char* what) {
  errno = 0;
  
  char* end;
  long value = strtol(sizeToken.value, &end, 10);
  
  if(errno == ERANGE || value > INT_MAX) {
    CompileError(sizeToken.line, "%s is too large", what);
  }
  
  if(value <= 0) {
    CompileError(sizeToken.line, "%s must be positive", what);
  }
  
  return (int) value;
}

void ExpectTerminator(Token token, LexerTokenType terminator);
Token ParseDictValue(DictAccess* access, Token token, int line);

// True if this token is one of + - * /
int IsArithmeticOperator(LexerTokenType type) {
  return type == TOKEN_OP_ADD || type == TOKEN_OP_SUB || type == TOKEN_OP_MUL || type == TOKEN_OP_DIV;
}

// True if the call 'name(' returns a bool
int CallReturnsBool(Token nameToken) {
  int funcIndex = FindFunction(nameToken.value);
  int builtinIndex = FindBuiltin(nameToken.value);
  
  return (funcIndex != -1 && functionSymbols[funcIndex].hasReturnValue &&
          !functionSymbols[funcIndex].returnsArray && functionSymbols[funcIndex].returnType == VAR_BOOL) ||
         (builtinIndex != -1 && builtinTable[builtinIndex].returnKind == RET_BOOL);
}

// True if the call 'name(' returns a str
int CallReturnsStr(Token nameToken) {
  int funcIndex = FindFunction(nameToken.value);
  int builtinIndex = FindBuiltin(nameToken.value);
  
  return (funcIndex != -1 && functionSymbols[funcIndex].hasReturnValue && functionSymbols[funcIndex].returnType == VAR_STR &&
          !functionSymbols[funcIndex].returnsArray) ||
         (builtinIndex != -1 && builtinTable[builtinIndex].returnKind == RET_STR);
}

// Parse the entries of a dictionary literal, after its '{', into the
// dictionary whose reference is on top of the reference stack (the reference
// stays there): "key": value, "key": value }. Returns the token after the '}'.
Token ParseDictLiteralBody(void) {
  Token token = LexerNext();
  
  while(token.type != TOKEN_RBRACE) {
    if(token.type != TOKEN_LIT_STRING) {
      CompileError(token.line, "A dictionary key must be a string, like \"name\"");
    }
    
    Token keyToken = token;
    Token colon = LexerNext();
    
    if(colon.type != TOKEN_COLON) {
      CompileError(colon.line, "Expected : after the key");
    }
    
    DictAccess entry = {0};
    
    entry.viaRef = 1;
    entry.keepRef = 1;
    entry.keyLiteral = keyToken.value;
    
    token = ParseDictValue(&entry, LexerNext(), keyToken.line);
    
    if(token.type == TOKEN_COMMA) {
      token = LexerNext();
      continue;
    }
    
    if(token.type != TOKEN_RBRACE) {
      CompileError(token.line, "Expected , or }");
    }
  }
  
  return LexerNext();
}

// Push a reference to a dictionary that is the source of a copy: a dictionary
// variable (or an entry of one that holds a dictionary), or a literal {...}
// that is built into a new temporary dictionary. Returns the token after it.
Token ParseDictSourceRef(Token token, int line) {
  if(token.type == TOKEN_LBRACE) {
    Instruction fresh = {0};
    
    fresh.opcode = OP_DICT_REF_NEW;
    fresh.line = line;
    
    EmitInstruction(fresh);
    
    return ParseDictLiteralBody();
  }
  
  if(token.type == TOKEN_IDENTIFIER) {
    Token afterName = LexerNext();
    
    // A function that returns a dictionary: it leaves a temporary copy on
    // the reference stack
    if(afterName.type == TOKEN_LPAREN) {
      int funcIndex = FindFunction(token.value);
      
      if(funcIndex == -1) {
        CompileError(token.line, "Undefined function \"%s\"", token.value);
      }
      
      if(!functionSymbols[funcIndex].hasReturnValue || functionSymbols[funcIndex].returnType != VAR_DICT) {
        CompileError(token.line, "Function '%s' does not return a dictionary", token.value);
      }
      
      return ParseFunctionCallArgs(funcIndex, token).next;
    }
    
    int index = FindSymbol(token.value);
    
    if(index != -1 && symbols[index].type == VAR_DICT) {
      DictAccess source = ParseDictAccess(token, afterName);
      
      DictAccessToRef(&source, line);
      
      return source.next;
    }
  }
  
  CompileError(token.line, "Expected a dictionary (a dictionary variable, or a literal like {\"key\": value})");
}

// Parse the value that goes into dictionary entry 'access' (in dict["key"] =
// value, or after the colon in a dictionary literal), and emit the code that
// stores it. The code that evaluates the element index and the key is
// already emitted. The value can be a number or math expression, a string,
// a bool, NONE, a dictionary (a variable, or a literal like {"a": 1}), or
// another dictionary entry (copied with the type it has). Returns the token
// after the value.
Token ParseDictValue(DictAccess* access, Token token, int line) {
  if(token.type == TOKEN_KW_NONE) {
    EmitInstruction(MakeDictInstruction(OP_DICT_SET_NONE, access, line));
    
    return LexerNext();
  }
  
  // A dictionary inside the dictionary: {"key": value, ...}
  if(token.type == TOKEN_LBRACE) {
    if(access->keepRef) {
      // Inside a literal: make the entry, then fill it through a reference to it
      EmitInstruction(MakeDictInstruction(OP_DICT_SET_NEWDICT, access, line));
      
      Instruction child = MakeDictInstruction(OP_DICT_REF_CHILD, access, line);
      
      EmitInstruction(child);
      
      Token after = ParseDictLiteralBody();
      
      Instruction done = {0};
      
      done.opcode = OP_DICT_REF_POP;
      done.line = line;
      
      EmitInstruction(done);
      
      return after;
    }
    
    // dict["key"] = {...}: build it in a temporary dictionary, then store that
    Instruction fresh = {0};
    
    fresh.opcode = OP_DICT_REF_NEW;
    fresh.line = line;
    
    EmitInstruction(fresh);
    
    Token after = ParseDictLiteralBody();
    
    EmitInstruction(MakeDictInstruction(OP_DICT_SET_COPY, access, line));
    
    return after;
  }
  
  // 0 = number, 1 = string, 2 = a dictionary (variable or entry), 3 = bool
  int kind = 0;
  Token afterName = {0};
  int hasAfterName = 0;
  
  if(token.type == TOKEN_LIT_STRING || token.type == TOKEN_KW_INPUT || token.type == TOKEN_KW_FORMAT || token.type == TOKEN_TYPE_STR) {
    kind = 1;
  } else if(token.type == TOKEN_LIT_BOOL) {
    kind = 3;
  } else if(token.type == TOKEN_IDENTIFIER) {
    afterName = LexerNext();
    hasAfterName = 1;
    
    if(afterName.type == TOKEN_LPAREN) {
      int funcIndex = FindFunction(token.value);
      
      if(funcIndex != -1 && functionSymbols[funcIndex].hasReturnValue && functionSymbols[funcIndex].returnType == VAR_DICT) {
        // dict["key"] = function(): the entry gets the dictionary it returns
        FunctionCallResult call = ParseFunctionCallArgs(funcIndex, token);
        
        EmitInstruction(MakeDictInstruction(OP_DICT_SET_COPY, access, line));
        
        return call.next;
      }
      
      if(CallReturnsStr(token)) {
        kind = 1;
      } else if(CallReturnsBool(token)) {
        kind = 3;
      }
    } else {
      int index = FindSymbol(token.value);
      
      if(index != -1 && symbols[index].type == VAR_STR) {
        kind = 1;
      } else if(index != -1 && symbols[index].type == VAR_BOOL) {
        kind = 3;
      } else if(index != -1 && symbols[index].type == VAR_DICT) {
        kind = 2;
      }
    }
  }
  
  if(kind == 1) {
    StringResult value = hasAfterName ? ParseStringIdentifier(token, afterName) : ParseStringValue(token);
    
    EmitPushStringValue(value, line);
    EmitInstruction(MakeDictInstruction(OP_DICT_SET_STR, access, line));
    
    return value.next;
  }
  
  if(kind == 3) {
    BoolResult value = hasAfterName ? ParseBoolIdentifier(token, afterName) : ParseBoolValue(token);
    
    Instruction set = MakeDictInstruction(OP_DICT_SET_NUM, access, line);
    
    set.valueType = VAR_BOOL;
    set.propagateNone = hasAfterName;
    
    EmitInstruction(set);
    
    return value.next;
  }
  
  if(kind == 2) {
    DictAccess source = ParseDictAccess(token, afterName);
    
    if(!source.hasKey) {
      // A whole dictionary: the entry gets a copy of it
      DictAccessToRef(&source, line);
      EmitInstruction(MakeDictInstruction(OP_DICT_SET_COPY, access, line));
      
      return source.next;
    }
    
    if(!IsArithmeticOperator(source.next.type)) {
      // A plain copy of the entry, whatever it holds
      EmitInstruction(MakeDictInstruction(OP_DICT_GET_DYN, &source, line));
      EmitInstruction(MakeDictInstruction(OP_DICT_SET_DYN, access, line));
      
      return source.next;
    }
    
    // Math on the entry: the result is a number
    Instruction get = MakeDictInstruction(OP_DICT_GET_NUM, &source, line);
    
    get.valueType = VAR_FLOAT;
    
    EmitInstruction(get);
    
    ExprResult math = {0};
    
    math.next = source.next;
    math.type = VAR_FLOAT;
    math.fromDict = 1;
    
    math = ParseNumericTermTail(math);
    math = ParseNumericExpressionTail(math);
    
    Instruction set = MakeDictInstruction(OP_DICT_SET_NUM, access, line);
    
    set.valueType = math.type;
    set.dictOp = 1;
    
    EmitInstruction(set);
    
    return math.next;
  }
  
  int valueStart = bytecodeCount;
  ExprResult value;
  
  if(hasAfterName) {
    value = ParseNumericIdentifier(token, afterName);
    value = ParseNumericTermTail(value);
    value = ParseNumericExpressionTail(value);
  } else {
    value = ParseNumericExpression(token);
  }
  
  if(value.type == VAR_BOOL) {
    CompileError(token.line, "Write a bool value as true, false, or a bool variable");
  }
  
  LexerTokenType after = value.next.type;
  
  if(after == TOKEN_OP_GT || after == TOKEN_OP_LT || after == TOKEN_OP_EQ || after == TOKEN_OP_GE ||
     after == TOKEN_OP_LE || after == TOKEN_OP_NE || after == TOKEN_KW_AND || after == TOKEN_KW_OR) {
    CompileError(value.next.line, "To store the result of a comparison, put it in a bool variable first: var bool ok = a > b; then dict[\"key\"] = ok;");
  }
  
  int valueEnd = bytecodeCount;
  
  // A single variable, array element, call or entry can be NONE, and then
  // the entry becomes NONE too
  int isBare = valueEnd > valueStart &&
    (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
     bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
     bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
     bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
  
  Instruction set = MakeDictInstruction(OP_DICT_SET_NUM, access, line);
  
  set.valueType = value.type;
  set.dictOp = value.fromDict ? 1 : 0;
  set.propagateNone = isBare;
  
  EmitInstruction(set);
  
  return value.next;
}

// var dict name;   var dict name[size];   var dict name = {"key": value, ...};
// var dict name = other;   var dict name[size] = {{...}, {...}};
// 'name' is the variable name token and 'next' the token after the name (and
// after the [size], if any).
Token ParseDictDeclaration(Token name, Token next, int isArray, int arraySize) {
  int index = DeclareSymbol(name.value, VAR_DICT, isArray, arraySize, 0, name.line);
  
  Instruction declare = {0};
  
  declare.opcode = OP_DECLARE_DICT;
  declare.varIndex = index;
  declare.isLocal = symbols[index].isLocal;
  declare.isArray = isArray;
  declare.arraySize = arraySize;
  declare.text = name.value;
  declare.line = name.line;
  
  EmitInstruction(declare);
  
  if(next.type == TOKEN_SEMICOLON) {
    return LexerNext();
  }
  
  if(next.type != TOKEN_OP_ASSIGN) {
    CompileError(next.line, "Expected ; or =");
  }
  
  Token after;
  Token open = LexerNext();
  
  if(isArray) {
    // = { {...}, {...} }: one dictionary literal for each element, in order
    if(open.type != TOKEN_LBRACE) {
      CompileError(open.line, "An array of dictionaries starts with {, like var dict %s[2] = {{\"key\": 1}, {\"key\": 2}};", name.value);
    }
    
    Token token = LexerNext();
    int element = 0;
    
    while(token.type != TOKEN_RBRACE) {
      if(token.type != TOKEN_LBRACE) {
        CompileError(token.line, "Every element of an array of dictionaries is a dictionary written with { }");
      }
      
      if(element >= arraySize) {
        CompileError(token.line, "Too many initial values for array '%s' of size %d", name.value, arraySize);
      }
      
      Instruction number = {0};
      
      number.opcode = OP_PUSH_NUMBER;
      number.numberValue = element;
      
      EmitInstruction(number);
      
      Instruction base = {0};
      
      base.opcode = OP_DICT_REF_VAR;
      base.varIndex = index;
      base.isLocal = symbols[index].isLocal;
      base.destIsArray = 1;
      base.line = token.line;
      
      EmitInstruction(base);
      
      token = ParseDictLiteralBody();
      
      Instruction done = {0};
      
      done.opcode = OP_DICT_REF_POP;
      done.line = token.line;
      
      EmitInstruction(done);
      
      element++;
      
      if(token.type == TOKEN_COMMA) {
        token = LexerNext();
        continue;
      }
      
      if(token.type != TOKEN_RBRACE) {
        CompileError(token.line, "Expected , or }");
      }
    }
    
    after = LexerNext();
  } else {
    // The new dictionary is the destination of a copy from the literal or
    // from the dictionary written after the =
    Instruction base = {0};
    
    base.opcode = OP_DICT_REF_VAR;
    base.varIndex = index;
    base.isLocal = symbols[index].isLocal;
    base.line = name.line;
    
    EmitInstruction(base);
    
    after = ParseDictSourceRef(open, name.line);
    
    Instruction copy = {0};
    
    copy.opcode = OP_DICT_COPY;
    copy.line = name.line;
    
    EmitInstruction(copy);
  }
  
  if(after.type != TOKEN_SEMICOLON) {
    CompileError(after.line, "Expected ;");
  }
  
  return LexerNext();
}

// A statement that starts with a dictionary: dict["key"] = value;
// dict["key"] += number;  dict["key"]++;  dict = other;  (also for an element
// of an array of dictionaries, dicts[i]["key"] = value;, and for a dictionary
// inside a dictionary, dict["a"]["b"] = value;). 'token' is the dictionary
// name and 'afterName' the token after it.
Token ParseDictStatement(Token token, Token afterName, LexerTokenType terminator) {
  DictAccess access = ParseDictAccess(token, afterName);
  Token op = access.next;
  
  // dict = other; dict = {...}; dicts[1] = dicts[0];
  if(!access.hasKey) {
    if(op.type != TOKEN_OP_ASSIGN) {
      CompileError(token.line, "Dictionary '%s' needs a key here, like %s[\"key\"] = value; or a whole dictionary on the right of =, like %s = other;", token.value, token.value, token.value);
    }
    
    DictAccessToRef(&access, token.line);
    
    Token after = ParseDictSourceRef(LexerNext(), token.line);
    
    Instruction copy = {0};
    
    copy.opcode = OP_DICT_COPY;
    copy.line = token.line;
    
    EmitInstruction(copy);
    
    ExpectTerminator(after, terminator);
    
    return LexerNext();
  }
  
  if(op.type == TOKEN_OP_ASSIGN) {
    Token after = ParseDictValue(&access, LexerNext(), token.line);
    
    ExpectTerminator(after, terminator);
    
    return LexerNext();
  }
  
  if(op.type == TOKEN_OP_PLUS_ASSIGN || op.type == TOKEN_OP_MINUS_ASSIGN) {
    ExprResult amount = ParseNumericExpression(LexerNext());
    
    if(amount.type == VAR_BOOL) {
      CompileError(op.line, "+= and -= need a number");
    }
    
    Instruction update = MakeDictInstruction(OP_DICT_UPDATE, &access, token.line);
    
    update.valueType = amount.type;
    update.dictOp = (op.type == TOKEN_OP_PLUS_ASSIGN ? 0 : 1) | (amount.fromDict ? 2 : 0);
    
    EmitInstruction(update);
    
    ExpectTerminator(amount.next, terminator);
    
    return LexerNext();
  }
  
  if(op.type == TOKEN_OP_INC || op.type == TOKEN_OP_DEC) {
    Token after = LexerNext();
    
    ExpectTerminator(after, terminator);
    
    Instruction one = {0};
    
    one.opcode = OP_PUSH_NUMBER;
    one.numberValue = 1;
    
    EmitInstruction(one);
    
    Instruction update = MakeDictInstruction(OP_DICT_UPDATE, &access, token.line);
    
    update.valueType = VAR_INT;
    update.dictOp = op.type == TOKEN_OP_INC ? 0 : 1;
    
    EmitInstruction(update);
    
    return LexerNext();
  }
  
  CompileError(op.line, "Expected = after a dictionary entry");
}

// A comparison that starts with a dictionary entry: dict["age"] >= 18,
// dict["name"] == "Delfin", dict["a"] == other["a"], dict["x"] == NONE. What
// the entry holds is only known when the program runs, so the compiler looks
// at what it is compared with: a string makes it a string comparison, a bool
// a bool comparison, another entry a comparison on whatever both hold, NONE
// asks if the entry is NONE, anything else is a number. An entry on its own
// is a condition: a bool entry is its value, a number is true if it is not 0.
CondResult ParseDictComparison(Token token) {
  DictAccess access = ParseDictAccess(token, LexerNext());
  
  RequireDictKey(&access, token);
  
  Instruction get = MakeDictInstruction(OP_DICT_GET_NUM, &access, token.line);
  
  get.valueType = VAR_FLOAT;
  
  int getIndex = EmitInstruction(get);
  
  ExprResult left = {0};
  
  left.next = access.next;
  left.type = VAR_FLOAT;
  left.dictBare = 1;
  left.fromDict = 1;
  
  LexerTokenType op = left.next.type;
  
  int isComparison = op == TOKEN_OP_GT || op == TOKEN_OP_LT || op == TOKEN_OP_EQ ||
                     op == TOKEN_OP_GE || op == TOKEN_OP_LE || op == TOKEN_OP_NE;
  
  if(!isComparison) {
    if(!IsArithmeticOperator(op)) {
      // The entry alone, as a condition
      bytecode[getIndex].valueType = VAR_BOOL;
      bytecode[getIndex].dictOp = 1;
      
      CondResult alone = {0};
      
      alone.next = left.next;
      alone.type = VAR_BOOL;
      
      return alone;
    }
    
    // Math on the entry (dict["a"] + 1 > 2)
    left = ParseNumericTermTail(left);
    left = ParseNumericExpressionTail(left);
    
    CondResult leftCond = {0};
    
    leftCond.next = left.next;
    leftCond.type = left.type;
    
    return ParseComparisonTail(leftCond, bytecodeCount, bytecodeCount);
  }
  
  int opLine = left.next.line;
  Token rhsToken = LexerNext();
  
  CondResult result = {0};
  
  result.type = VAR_BOOL;
  
  // dict["x"] == NONE, dict["x"] != NONE
  if(rhsToken.type == TOKEN_KW_NONE) {
    if(op != TOKEN_OP_EQ && op != TOKEN_OP_NE) {
      CompileError(opLine, "NONE can only be compared with == or !=");
    }
    
    bytecode[getIndex].opcode = OP_DICT_IS_NONE;
    bytecode[getIndex].dictOp = op == TOKEN_OP_EQ ? 0 : 1;
    
    result.next = LexerNext();
    
    return result;
  }
  
  // What is on the right: 0 = a number, 1 = a string, 2 = another entry,
  // 3 = a bool
  int rhsKind = 0;
  Token rhsAfter = {0};
  int hasRhsAfter = 0;
  
  if(rhsToken.type == TOKEN_LIT_BOOL) {
    rhsKind = 3;
  } else if(LooksLikeGeneralStringValue(rhsToken)) {
    rhsKind = 1;
  } else if(rhsToken.type == TOKEN_IDENTIFIER) {
    rhsAfter = LexerNext();
    hasRhsAfter = 1;
    
    if(rhsAfter.type == TOKEN_LPAREN) {
      if(CallReturnsBool(rhsToken)) {
        rhsKind = 3;
      }
    } else {
      int index = FindSymbol(rhsToken.value);
      
      if(index != -1 && symbols[index].type == VAR_STR) {
        rhsKind = 1;
      } else if(index != -1 && symbols[index].type == VAR_DICT) {
        rhsKind = 2;
      } else if(index != -1 && symbols[index].type == VAR_BOOL) {
        rhsKind = 3;
      }
    }
  }
  
  if(rhsKind == 1) {
    if(op != TOKEN_OP_EQ && op != TOKEN_OP_NE) {
      CompileError(opLine, "Strings can only be compared with == or !=");
    }
    
    // The entry on the left has to be a string: its text is already pushed
    bytecode[getIndex].opcode = OP_DICT_GET_STR;
    bytecode[getIndex].valueType = VAR_STR;
    
    StringResult rhs = hasRhsAfter ? ParseStringIdentifier(rhsToken, rhsAfter) : ParseStringValue(rhsToken);
    
    EmitPushStringValue(rhs, opLine);
    
    Instruction cmp = {0};
    
    cmp.opcode = (op == TOKEN_OP_EQ) ? OP_CMP_STR_EQ : OP_CMP_STR_NE;
    cmp.line = opLine;
    
    EmitInstruction(cmp);
    
    result.next = rhs.next;
    
    return result;
  }
  
  Instruction cmp = {0};
  
  cmp.line = opLine;
  
  if(rhsKind == 3) {
    if(op != TOKEN_OP_EQ && op != TOKEN_OP_NE) {
      CompileError(opLine, "A bool can only be compared with == or !=");
    }
    
    // The entry on the left has to be a bool
    bytecode[getIndex].valueType = VAR_BOOL;
    
    BoolResult rhs = hasRhsAfter ? ParseBoolIdentifier(rhsToken, rhsAfter) : ParseBoolValue(rhsToken);
    
    result.next = rhs.next;
  } else if(rhsKind == 2) {
    DictAccess right = ParseDictAccess(rhsToken, rhsAfter);
    
    RequireDictKey(&right, rhsToken);
    
    if(!IsArithmeticOperator(right.next.type)) {
      // Entry against entry: compared as whatever both of them hold
      bytecode[getIndex].opcode = OP_DICT_GET_DYN;
      
      EmitInstruction(MakeDictInstruction(OP_DICT_GET_DYN, &right, opLine));
      
      cmp.opcode = OP_DICT_CMP;
      cmp.dictOp = op == TOKEN_OP_EQ ? 0 : op == TOKEN_OP_NE ? 1 : op == TOKEN_OP_GT ? 2 :
                   op == TOKEN_OP_LT ? 3 : op == TOKEN_OP_GE ? 4 : 5;
      
      EmitInstruction(cmp);
      
      result.next = right.next;
      
      return result;
    }
    
    // Math on the entry on the right: both sides are numbers
    Instruction rightGet = MakeDictInstruction(OP_DICT_GET_NUM, &right, opLine);
    
    rightGet.valueType = VAR_FLOAT;
    
    EmitInstruction(rightGet);
    
    ExprResult math = {0};
    
    math.next = right.next;
    math.type = VAR_FLOAT;
    math.fromDict = 1;
    
    math = ParseNumericTermTail(math);
    math = ParseNumericExpressionTail(math);
    
    result.next = math.next;
  } else if(hasRhsAfter) {
    ExprResult right = ParseNumericIdentifier(rhsToken, rhsAfter);
    
    right = ParseNumericTermTail(right);
    right = ParseNumericExpressionTail(right);
    
    result.next = right.next;
  } else {
    CondResult right = ParseConditionOperand(rhsToken);
    
    result.next = right.next;
  }
  
  cmp.opcode = op == TOKEN_OP_EQ ? OP_CMP_EQ : op == TOKEN_OP_NE ? OP_CMP_NE : op == TOKEN_OP_GT ? OP_CMP_GT :
               op == TOKEN_OP_LT ? OP_CMP_LT : op == TOKEN_OP_GE ? OP_CMP_GE : OP_CMP_LE;
  
  EmitInstruction(cmp);
  
  return result;
}

Token ParseVarDeclaration() {
  Token type = LexerNext();
  
  VarType varType;
  
  if(type.type == TOKEN_TYPE_INT) {
    varType = VAR_INT;
  } else if(type.type == TOKEN_TYPE_FLOAT) {
    varType = VAR_FLOAT;
  } else if(type.type == TOKEN_TYPE_STR) {
    varType = VAR_STR;
  } else if(type.type == TOKEN_TYPE_BOOL) {
    varType = VAR_BOOL;
  } else if(type.type == TOKEN_TYPE_DICT) {
    varType = VAR_DICT;
  } else {
    CompileError(type.line, "Expected type");
  }
  
  Token afterType = LexerNext();
  
  // Optional str[size] form, sets the max characters per string
  int strSize = 0;
  
  if(varType == VAR_STR && afterType.type == TOKEN_LBRACKET) {
    Token sizeToken = LexerNext();
    
    if(sizeToken.type != TOKEN_LIT_NUMBER) {
      CompileError(sizeToken.line, "Expected string size");
    }
    
    strSize = ParsePositiveSize(sizeToken, "String size");
    
    Token closeBracket = LexerNext();
    
    if(closeBracket.type != TOKEN_RBRACKET) {
      CompileError(closeBracket.line, "Expected ]");
    }
    
    afterType = LexerNext();
  }
  
  Token name = afterType;
  
  if(name.type == TOKEN_ERROR) {
    CompileError(name.line, "%s", name.value);
  }
  
  if(name.type != TOKEN_IDENTIFIER) {
    CompileError(name.line, "Expected variable name");
  }
  
  Token next = LexerNext();
  
  // Optional [arraySize] form, makes this an array declaration
  int isArray = 0;
  int arraySize = 1;
  
  if(next.type == TOKEN_LBRACKET) {
    isArray = 1;
    
    Token sizeToken = LexerNext();
    
    if(sizeToken.type != TOKEN_LIT_NUMBER) {
      CompileError(sizeToken.line, "Expected array size");
    }
    
    arraySize = ParsePositiveSize(sizeToken, "Array size");
    
    Token closeBracket = LexerNext();
    
    if(closeBracket.type != TOKEN_RBRACKET) {
      CompileError(closeBracket.line, "Expected ]");
    }
    
    next = LexerNext();
  }
  
  if(varType == VAR_DICT) {
    return ParseDictDeclaration(name, next, isArray, arraySize);
  }
  
  if(isArray) {
    int index = DeclareSymbol(name.value, varType, 1, arraySize, strSize, name.line);
    
    Instruction declareInstr = {0};
    
    declareInstr.opcode = (varType == VAR_INT) ? OP_DECLARE_INT :
                           (varType == VAR_FLOAT) ? OP_DECLARE_FLOAT :
                           (varType == VAR_BOOL) ? OP_DECLARE_BOOL : OP_DECLARE_STR;
    declareInstr.varIndex = index;
    declareInstr.isLocal = symbols[index].isLocal;
    declareInstr.isArray = 1;
    declareInstr.arraySize = arraySize;
    declareInstr.strSize = strSize;
    declareInstr.line = name.line;
    
    declareInstr.text = name.value;
    
    EmitInstruction(declareInstr);
    
    // No initializer: every element stays NONE, as set up by the declare above
    if(next.type == TOKEN_SEMICOLON) {
      return LexerNext();
    }
    
    if(next.type != TOKEN_OP_ASSIGN) {
      CompileError(next.line, "Expected ; or =");
    }
    
    Token afterAssign = LexerNext();
    
    // Function call returning an array, used directly as the initializer:
    // "var int result[5] = buildArray();" -- the declare above already gave
    // this variable its own fresh storage, so all that's left is to adopt
    // the returned array's contents into it.
    if(afterAssign.type == TOKEN_IDENTIFIER) {
      Token afterCallName = LexerNext();
      
      if(afterCallName.type == TOKEN_LPAREN) {
        int funcIndex = FindFunction(afterAssign.value);
        
        if(funcIndex == -1) {
          CompileError(afterAssign.line, "Undefined function \"%s\"", afterAssign.value);
        }
        
        FunctionSymbol* callee = &functionSymbols[funcIndex];
        
        if(!callee->hasReturnValue || !callee->returnsArray) {
          CompileError(afterAssign.line, "Function '%s' does not return an array", afterAssign.value);
        }
        
        if(callee->returnType != varType || callee->returnArraySize != arraySize) {
          CompileError(afterAssign.line, "Function '%s' returns an array of a different type or size", afterAssign.value);
        }
        
        FunctionCallResult call = ParseFunctionCallArgs(funcIndex, afterAssign);
        
        if(call.next.type != TOKEN_SEMICOLON) {
          CompileError(call.next.line, "Expected ;");
        }
        
        Instruction capture = {0};
        
        capture.opcode = (varType == VAR_STR) ? OP_CAPTURE_RETURNED_STR_ARR : OP_CAPTURE_RETURNED_ARR;
        capture.varIndex = index;
        capture.isLocal = symbols[index].isLocal;
        capture.line = afterAssign.line;
        
        EmitInstruction(capture);
        
        return LexerNext();
      }
      
      // Not a call after all (e.g. a plain identifier isn't valid here, but
      // let the normal error paths below handle it); afterCallName was
      // consumed either way, so fall through using it as the next token to
      // parse against. Only the list/broadcast forms are valid past this
      // point, and neither starts with a bare identifier, so this will
      // correctly fail with a clear error rather than silently doing nothing.
      afterAssign = afterCallName;
    }
    
    if(afterAssign.type == TOKEN_LBRACE) {
      // List form: { v1, v2, ..., vn }, applied in order starting at index 0.
      // Any elements past the last listed value stay NONE.
      int elementIndex = 0;
      
      Token itemToken = LexerNext();
      
      if(itemToken.type != TOKEN_RBRACE) {
        while(1) {
          if(elementIndex >= arraySize) {
            CompileError(itemToken.line, "Too many initializer values for array of size %d", arraySize);
          }
          
          Token afterItem = EmitArrayElementStore(varType, index, symbols[index].isLocal, elementIndex, itemToken);
          
          elementIndex++;
          
          if(afterItem.type == TOKEN_COMMA) {
            itemToken = LexerNext();
            continue;
          }
          
          if(afterItem.type == TOKEN_RBRACE) {
            break;
          }
          
          CompileError(afterItem.line, "Expected , or }");
        }
      }
      
      Token afterBrace = LexerNext();
      
      if(afterBrace.type != TOKEN_SEMICOLON) {
        CompileError(afterBrace.line, "Expected ;");
      }
      
      return LexerNext();
    }
    
    // Broadcast form: a single value applied to every element. The value is
    // evaluated once and the VM fills every element with it, so bytecode size
    // stays constant no matter how large the array is.
    Token afterValue;
    
    if(varType == VAR_STR) {
      StringResult value = ParseStringValue(afterAssign);
      
      Instruction broadcast = {0};
      
      broadcast.opcode = OP_BROADCAST_STR_ARR;
      broadcast.varIndex = index;
      broadcast.isLocal = symbols[index].isLocal;
      broadcast.storeNone = value.isNoneLiteral;
      broadcast.srcVarIndex = value.srcVarIndex;
      broadcast.srcIsArray = value.srcIsArray;
      broadcast.srcIsLocal = value.srcIsLocal;
      broadcast.sourceFromArgStack = value.sourceFromArgStack;
      broadcast.sourceFromReturnedArrIndex = value.sourceFromReturnedArrIndex;
      broadcast.line = afterAssign.line;
      
      broadcast.stringLiteral = value.literal;
      
      EmitInstruction(broadcast);
      
      afterValue = value.next;
    } else if(varType == VAR_BOOL) {
      BoolResult value = ParseBoolValue(afterAssign);
      
      Instruction broadcast = {0};
      
      broadcast.opcode = OP_BROADCAST_ARR;
      broadcast.varIndex = index;
      broadcast.isLocal = symbols[index].isLocal;
      broadcast.storeNone = value.isNoneLiteral;
      broadcast.line = afterAssign.line;
      
      EmitInstruction(broadcast);
      
      afterValue = value.next;
    } else if(afterAssign.type == TOKEN_KW_NONE) {
      Instruction broadcast = {0};
      
      broadcast.opcode = OP_BROADCAST_ARR;
      broadcast.varIndex = index;
      broadcast.isLocal = symbols[index].isLocal;
      broadcast.storeNone = 1;
      broadcast.line = afterAssign.line;
      
      EmitInstruction(broadcast);
      
      afterValue = LexerNext();
    } else {
      ExprResult result = ParseNumericExpression(afterAssign);
      
      if(varType == VAR_INT) {
      
        AdaptDictReadToInt(&result);
      
      }
      
      if(varType == VAR_INT && result.type == VAR_FLOAT) {
        CompileError(afterAssign.line, "Cannot assign float value to int array");
      }
      
      Instruction broadcast = {0};
      
      broadcast.opcode = OP_BROADCAST_ARR;
      broadcast.varIndex = index;
      broadcast.isLocal = symbols[index].isLocal;
      broadcast.line = afterAssign.line;
      
      EmitInstruction(broadcast);
      
      afterValue = result.next;
    }
    
    if(afterValue.type != TOKEN_SEMICOLON) {
      CompileError(afterValue.line, "Expected ;");
    }
    
    return LexerNext();
  }
  
  if(varType == VAR_STR) {
    StringResult value = {0};
    
    if(next.type == TOKEN_OP_ASSIGN) {
      value = ParseStringValue(LexerNext());
    } else {
      // No initializer at all: starts as NONE
      value.srcVarIndex = -1;
      value.isNoneLiteral = 1;
      value.next = next;
    }
    
    if(value.next.type != TOKEN_SEMICOLON) {
      CompileError(value.next.line, "Expected ;");
    }
    
    int index = DeclareSymbol(name.value, varType, 0, 1, strSize, name.line);
    
    Instruction instruction = {0};
    
    instruction.opcode = OP_DECLARE_STR;
    instruction.varIndex = index;
    instruction.isLocal = symbols[index].isLocal;
    instruction.strSize = strSize;
    instruction.storeNone = value.isNoneLiteral;
    instruction.srcVarIndex = value.srcVarIndex;
    instruction.srcIsArray = value.srcIsArray;
    instruction.srcIsLocal = value.srcIsLocal;
    instruction.sourceFromArgStack = value.sourceFromArgStack;
    instruction.sourceFromReturnedArrIndex = value.sourceFromReturnedArrIndex;
    instruction.line = name.line;
    
    instruction.text = name.value;
    
    instruction.stringLiteral = value.literal;
    
    EmitInstruction(instruction);
    
    return LexerNext();
  }
  
  if(varType == VAR_BOOL) {
    Token nextAfter;
    int storeNone = 0;
    int propagateNone = 0;
    
    if(next.type == TOKEN_OP_ASSIGN) {
      Token afterEq = LexerNext();
      
      if(afterEq.type == TOKEN_KW_NONE) {
        storeNone = 1;
        nextAfter = LexerNext();
      } else {
        // Any bool-typed expression is allowed here, not just a bare
        // literal or variable -- a comparison (a >= b) or a logical
        // combination (a and b) is just as valid a bool value, the same
        // way it's valid as an if/while condition. ParseOrExpr is the same
        // general entry point those use.
        int valueStart = bytecodeCount;
        CondResult value = ParseOrExpr(afterEq);
        int valueEnd = bytecodeCount;
        
        propagateNone = valueEnd > valueStart &&
          (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
           bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
         bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
         bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
        nextAfter = value.next;
      }
    } else {
      // No initializer at all: starts as NONE
      storeNone = 1;
      nextAfter = next;
    }
    
    if(nextAfter.type != TOKEN_SEMICOLON) {
      CompileError(nextAfter.line, "Expected ;");
    }
    
    int index = DeclareSymbol(name.value, varType, 0, 1, 0, name.line);
    
    Instruction instruction = {0};
    
    instruction.opcode = OP_DECLARE_BOOL;
    instruction.varIndex = index;
    instruction.isLocal = symbols[index].isLocal;
    instruction.storeNone = storeNone;
    instruction.propagateNone = propagateNone;
    instruction.line = name.line;
    
    instruction.text = name.value;
    
    EmitInstruction(instruction);
    
    return LexerNext();
  }
  
  // int or float
  Token nextAfter;
  int storeNone = 0;
  int propagateNone = 0;
  
  if(next.type == TOKEN_OP_ASSIGN) {
    Token value = LexerNext();
    
    if(value.type == TOKEN_KW_NONE) {
      storeNone = 1;
      nextAfter = LexerNext();
    } else {
      int valueStart = bytecodeCount;
      ExprResult exprResult = ParseNumericExpression(value);
      int valueEnd = bytecodeCount;
      
      if(varType == VAR_INT) {
      
        AdaptDictReadToInt(&exprResult);
      
      }
      
      if(varType == VAR_INT && exprResult.type == VAR_FLOAT) {
        CompileError(value.line, "Cannot assign float value to int variable '%s'", name.value);
      }
      
      propagateNone = valueEnd > valueStart &&
        (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
     bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
         bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
         bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
      
      nextAfter = exprResult.next;
    }
  } else {
    // No initializer at all: starts as NONE
    storeNone = 1;
    nextAfter = next;
  }
  
  if(nextAfter.type != TOKEN_SEMICOLON) {
    CompileError(nextAfter.line, "Expected ;");
  }
  
  int index = DeclareSymbol(name.value, varType, 0, 1, 0, name.line);
  
  Instruction instruction = {0};
  
  instruction.opcode = (varType == VAR_INT) ? OP_DECLARE_INT : OP_DECLARE_FLOAT;
  instruction.varIndex = index;
  instruction.isLocal = symbols[index].isLocal;
  instruction.storeNone = storeNone;
  instruction.propagateNone = propagateNone;
  instruction.line = name.line;
  
  instruction.text = name.value;
  
  EmitInstruction(instruction);
  
  return LexerNext();
}

// Parse an identifier-led statement: assignment, or increment/decrement,
// for either a scalar variable or one array element.
// Check that 'token' matches the expected statement terminator (';' for a
// normal statement, ')' for a for-loop's increment clause), stopping the
// program with a clear error if not.
void ExpectTerminator(Token token, LexerTokenType terminator) {
  if(token.type != terminator) {
    CompileError(token.line, terminator == TOKEN_RPAREN ? "Expected )" : "Expected ;");
  }
}

// Parse an identifier-led statement: assignment, increment/decrement, or a
// function call (its return value, if any, is discarded), for either a
// scalar variable or one array element. 'terminator' is the token that ends
// the statement: ';' for a normal statement, or ')' when this is used as a
// for-loop's increment clause.
Token ParseIdentifierStatement(Token token, LexerTokenType terminator) {
  return ParseIdentifierStatementFrom(token, LexerNext(), terminator);
}

// Same as ParseIdentifierStatement, but takes an already-peeked lookahead
// token instead of reading it itself -- used by the sscanf()/split()
// dispatch in ParseStatement, which needs that same one token of lookahead
// to tell those two apart from an ordinary identifier statement first.
Token ParseIdentifierStatementFrom(Token token, Token afterName, LexerTokenType terminator) {
  if(afterName.type == TOKEN_LPAREN) {
    if(strcmp(token.value, "len") == 0 || FindBuiltin(token.value) != -1) {
      Token next;
      VarType resultType;
      
      if(strcmp(token.value, "len") == 0) {
        ExprResult result = ParseLenCall(token);
        
        next = result.next;
        resultType = result.type;
      } else {
        int builtinIndex = FindBuiltin(token.value);
        
        BuiltinCallResult call = ParseBuiltinCall(builtinIndex, token);
        
        next = call.next;
        resultType = call.type;
      }
      
      Instruction pop = {0};
      
      pop.opcode = resultType == VAR_STR ? OP_POP_STRING_VALUE : OP_POP;
      pop.line = token.line;
      
      EmitInstruction(pop);
      
      ExpectTerminator(next, terminator);
      
      return LexerNext();
    }
    
    int funcIndex = FindFunction(token.value);
    
    if(funcIndex == -1) {
      CompileError(token.line, "Undefined function \"%s\"", token.value);
    }
    
    FunctionCallResult call = ParseFunctionCallArgs(funcIndex, token);
    
    if(call.hasReturnValue) {
      // Statement context: the return value isn't used, discard it. Each kind
      // of return value lives on its own stack, so which opcode discards it
      // depends on the return type.
      if(call.returnsArray) {
        Instruction discardArr = {0};
        
        discardArr.opcode = OP_DISCARD_RETURNED_ARR;
        discardArr.line = token.line;
        
        EmitInstruction(discardArr);
      } else if(call.returnType == VAR_DICT) {
        Instruction popDict = {0};
        
        popDict.opcode = OP_DICT_REF_POP;
        popDict.line = token.line;
        
        EmitInstruction(popDict);
      } else if(call.returnType == VAR_STR) {
        Instruction popStr = {0};
        
        popStr.opcode = OP_POP_STRING_VALUE;
        popStr.line = token.line;
        
        EmitInstruction(popStr);
      } else {
        Instruction popNum = {0};
        
        popNum.opcode = OP_POP;
        popNum.line = token.line;
        
        EmitInstruction(popNum);
      }
    }
    
    ExpectTerminator(call.next, terminator);
    
    return LexerNext();
  }
  
  int index = FindSymbol(token.value);
  
  if(index == -1) {
    CompileError(token.line, "Undefined symbol \"%s\"", token.value);
  }
  
  if(symbols[index].type == VAR_DICT) {
    return ParseDictStatement(token, afterName, terminator);
  }
  
  int destIsLocal = symbols[index].isLocal;
  
  int isIndexed = symbols[index].isArray;
  int idxStart = 0;
  int idxEnd = 0;
  
  Token next;
  
  if(isIndexed) {
    if(afterName.type != TOKEN_LBRACKET) {
      CompileError(token.line, "Variable '%s' is an array and must be indexed", token.value);
    }
    
    idxStart = bytecodeCount;
    
    ExprResult idxExpr = ParseNumericExpression(LexerNext());
    
    AdaptDictReadToInt(&idxExpr);
    
    if(idxExpr.type != VAR_INT) {
      CompileError(token.line, "Array index must be an int");
    }
    
    idxEnd = bytecodeCount;
    
    if(idxExpr.next.type != TOKEN_RBRACKET) {
      CompileError(idxExpr.next.line, "Expected ]");
    }
    
    next = LexerNext();
  } else {
    if(afterName.type == TOKEN_LBRACKET) {
      CompileError(token.line, "Variable '%s' is not an array", token.value);
    }
    
    next = afterName;
  }
  
  // variabel++; or variabel--;
  if(next.type == TOKEN_OP_INC || next.type == TOKEN_OP_DEC) {
    if(symbols[index].type != VAR_INT) {
      CompileError(token.line, "Increment/decrement only supported for int variables");
    }
    
    Token semicolon = LexerNext();
    
    ExpectTerminator(semicolon, terminator);
    
    if(isIndexed) {
      // Duplicate the index bytecode: one copy to read, one to write back
      DuplicateInstructions(idxStart, idxEnd);
    }
    
    Instruction pushVar = {0};
    
    pushVar.opcode = isIndexed ? OP_PUSH_ARR : OP_PUSH_VAR;
    pushVar.varIndex = index;
    pushVar.isLocal = destIsLocal;
    pushVar.line = token.line;
    
    EmitInstruction(pushVar);
    
    Instruction pushOne = {0};
    
    pushOne.opcode = OP_PUSH_NUMBER;
    pushOne.numberValue = 1;
    
    EmitInstruction(pushOne);
    
    Instruction op = {0};
    
    op.opcode = (next.type == TOKEN_OP_INC) ? OP_ADD : OP_SUB;
    
    EmitInstruction(op);
    
    Instruction store = {0};
    
    store.opcode = isIndexed ? OP_STORE_ARR : OP_STORE_VAR;
    store.varIndex = index;
    store.isLocal = destIsLocal;
    store.line = token.line;
    
    EmitInstruction(store);
    
    return LexerNext();
  }
  
  // variabel += expr; or variabel -= expr;
  if(next.type == TOKEN_OP_PLUS_ASSIGN || next.type == TOKEN_OP_MINUS_ASSIGN) {
    VarType compoundType = symbols[index].type;
    
    if(compoundType != VAR_INT && compoundType != VAR_FLOAT) {
      CompileError(token.line, "+= and -= are only supported for int and float variables");
    }
    
    if(isIndexed) {
      // Duplicate the index bytecode: one copy to read the current value, one
      // still on the stack (from the earlier index parse above) to write back
      DuplicateInstructions(idxStart, idxEnd);
    }
    
    Instruction pushCurrent = {0};
    
    pushCurrent.opcode = isIndexed ? OP_PUSH_ARR : OP_PUSH_VAR;
    pushCurrent.varIndex = index;
    pushCurrent.isLocal = destIsLocal;
    pushCurrent.line = token.line;
    
    EmitInstruction(pushCurrent);
    
    Token rhsToken = LexerNext();
    ExprResult rhs = ParseNumericExpression(rhsToken);
    
    if(compoundType == VAR_INT) {
    
      AdaptDictReadToInt(&rhs);
    
    }
    
    if(compoundType == VAR_INT && rhs.type == VAR_FLOAT) {
      CompileError(rhsToken.line, "Cannot use a float value with += or -= on int variable '%s'", token.value);
    }
    
    ExpectTerminator(rhs.next, terminator);
    
    Instruction op = {0};
    
    op.opcode = (next.type == TOKEN_OP_PLUS_ASSIGN) ? OP_ADD : OP_SUB;
    op.line = next.line;
    
    EmitInstruction(op);
    
    Instruction store = {0};
    
    store.opcode = isIndexed ? OP_STORE_ARR : OP_STORE_VAR;
    store.varIndex = index;
    store.isLocal = destIsLocal;
    store.line = token.line;
    
    EmitInstruction(store);
    
    return LexerNext();
  }
  
  // Validate assignment operator
  if(next.type != TOKEN_OP_ASSIGN) {
    CompileError(next.line, "Expected =");
  }
  
  VarType varType = symbols[index].type;
  
  if(varType == VAR_STR) {
    StringResult value = ParseStringValue(LexerNext());
    
    ExpectTerminator(value.next, terminator);
    
    Instruction instruction = {0};
    
    instruction.opcode = OP_STORE_STR;
    instruction.varIndex = index;
    instruction.isLocal = destIsLocal;
    instruction.destIsArray = isIndexed;
    instruction.storeNone = value.isNoneLiteral;
    instruction.srcVarIndex = value.srcVarIndex;
    instruction.srcIsArray = value.srcIsArray;
    instruction.srcIsLocal = value.srcIsLocal;
    instruction.sourceFromArgStack = value.sourceFromArgStack;
    instruction.sourceFromReturnedArrIndex = value.sourceFromReturnedArrIndex;
    instruction.line = token.line;
    
    instruction.stringLiteral = value.literal;
    
    EmitInstruction(instruction);
  } else if(varType == VAR_BOOL) {
    Token afterAssignToken = LexerNext();
    int storeNoneFlag;
    int isBareCopy;
    Token nextTok;
    
    if(afterAssignToken.type == TOKEN_KW_NONE) {
      storeNoneFlag = 1;
      isBareCopy = 0;
      nextTok = LexerNext();
    } else {
      int valueStart = bytecodeCount;
      CondResult value = ParseOrExpr(afterAssignToken);
      int valueEnd = bytecodeCount;
      
      storeNoneFlag = 0;
      isBareCopy = valueEnd > valueStart &&
        (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
         bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
         bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
         bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
      nextTok = value.next;
    }
    
    ExpectTerminator(nextTok, terminator);
    
    Instruction instruction = {0};
    
    instruction.opcode = isIndexed ? OP_STORE_ARR : OP_STORE_VAR;
    instruction.varIndex = index;
    instruction.isLocal = destIsLocal;
    instruction.storeNone = storeNoneFlag;
    instruction.propagateNone = isBareCopy;
    instruction.line = token.line;
    
    EmitInstruction(instruction);
  } else {
    Token value = LexerNext();
    
    if(value.type == TOKEN_KW_NONE) {
      Token semicolon = LexerNext();
      
      ExpectTerminator(semicolon, terminator);
      
      Instruction instruction = {0};
      
      instruction.opcode = isIndexed ? OP_STORE_ARR : OP_STORE_VAR;
      instruction.varIndex = index;
      instruction.isLocal = destIsLocal;
      instruction.storeNone = 1;
      instruction.line = token.line;
      
      EmitInstruction(instruction);
    } else {
      int valueStart = bytecodeCount;
      ExprResult result = ParseNumericExpression(value);
      int valueEnd = bytecodeCount;
      
      if(varType == VAR_INT) {
      
        AdaptDictReadToInt(&result);
      
      }
      
      if(varType == VAR_INT && result.type == VAR_FLOAT) {
        CompileError(value.line, "Cannot assign float value to int variable '%s'", token.value);
      }
      
      ExpectTerminator(result.next, terminator);
      
      int propagateNone = valueEnd > valueStart &&
        (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
     bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
         bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
         bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
      
      Instruction instruction = {0};
      
      instruction.opcode = isIndexed ? OP_STORE_ARR : OP_STORE_VAR;
      instruction.varIndex = index;
      instruction.isLocal = destIsLocal;
      instruction.propagateNone = propagateNone;
      instruction.line = token.line;
      
      EmitInstruction(instruction);
    }
  }
  
  return LexerNext();
}

// Parse the print statement, from just after the 'print' keyword's identification.
Token ParsePrintStatement() {
  Token value = LexerNext();
  
  // Print the result of an input prompt, format(), or str() call directly,
  // e.g. print input "Age: "; or print format("Score: %d", score); or
  // print str(42);
  if(value.type == TOKEN_KW_INPUT || value.type == TOKEN_KW_FORMAT || value.type == TOKEN_TYPE_STR) {
    StringResult result = ParseStringValue(value);
    
    if(result.next.type != TOKEN_SEMICOLON) {
      CompileError(result.next.line, "Expected ;");
    }
    
    Instruction printInstruction = {0};
    
    printInstruction.opcode = OP_PRINT_STRING_VALUE;
    printInstruction.line = value.line;
    
    EmitInstruction(printInstruction);
    
    return LexerNext();
  }
  
  // Print string literal
  if(value.type == TOKEN_LIT_STRING) {
    Token afterLiteral = LexerNext();
    
    // print "%s", arg1, arg2, ...; -- same format machinery as format(),
    // just built and printed directly instead of being assigned anywhere.
    if(afterLiteral.type == TOKEN_COMMA) {
      StringResult fmtValue = {0};
      
      fmtValue.literal = value.value;
      fmtValue.srcVarIndex = -1;
      fmtValue.next = afterLiteral;
      
      Token next = EmitFormatArgsAndBuild(value, fmtValue, TOKEN_SEMICOLON);
      
      Instruction printInstruction = {0};
      
      printInstruction.opcode = OP_PRINT_STRING_VALUE;
      printInstruction.line = value.line;
      
      EmitInstruction(printInstruction);
      
      return next;
    }
    
    if(afterLiteral.type != TOKEN_SEMICOLON) {
      CompileError(afterLiteral.line, "Expected ;");
    }
    
    Instruction instruction = {0};
    
    instruction.opcode = OP_PRINT;
    
    instruction.text = value.value;
    
    EmitInstruction(instruction);
    
    return LexerNext();
  }
  
  // Print bool literal
  if(value.type == TOKEN_LIT_BOOL) {
    Token semicolon = LexerNext();
    
    if(semicolon.type != TOKEN_SEMICOLON) {
      CompileError(semicolon.line, "Expected ;");
    }
    
    Instruction pushInstruction = {0};
    
    pushInstruction.opcode = OP_PUSH_NUMBER;
    pushInstruction.numberValue = ParseIntLiteral(value);
    
    EmitInstruction(pushInstruction);
    
    Instruction printInstruction = {0};
    
    printInstruction.opcode = OP_PRINT_VALUE;
    printInstruction.valueType = VAR_BOOL;
    
    EmitInstruction(printInstruction);
    
    return LexerNext();
  }
  
  if(value.type == TOKEN_IDENTIFIER) {
    Token afterName = LexerNext();
    
    if(afterName.type == TOKEN_LPAREN) {
      if(strcmp(value.value, "len") == 0 || FindBuiltin(value.value) != -1) {
        ExprResult numResult = {0};
        StringResult strResult = {0};
        int isStr = 0;
        
        if(strcmp(value.value, "len") == 0) {
          numResult = ParseLenCall(value);
        } else {
          int builtinIndex = FindBuiltin(value.value);
          
          if(builtinTable[builtinIndex].returnKind == RET_STR) {
            BuiltinCallResult call = ParseBuiltinCall(builtinIndex, value);
            
            strResult.next = call.next;
            strResult.srcVarIndex = -1;
            strResult.sourceFromArgStack = 1;
            isStr = 1;
          } else {
            BuiltinCallResult call = ParseBuiltinCall(builtinIndex, value);
            
            numResult.next = call.next;
            numResult.type = call.type;
          }
        }
        
        Token semicolon = isStr ? strResult.next : numResult.next;
        
        if(semicolon.type != TOKEN_SEMICOLON) {
          CompileError(semicolon.line, "Expected ;");
        }
        
        Instruction printInstruction = {0};
        
        printInstruction.line = value.line;
        
        if(isStr) {
          printInstruction.opcode = OP_PRINT_STRING_VALUE;
        } else {
          printInstruction.opcode = OP_PRINT_VALUE;
          printInstruction.valueType = numResult.type;
          printInstruction.propagateNone = 1;
        }
        
        EmitInstruction(printInstruction);
        
        return LexerNext();
      }
      
      int funcIndex = FindFunction(value.value);
      
      if(funcIndex == -1) {
        CompileError(value.line, "Undefined function \"%s\"", value.value);
      }
      
      FunctionSymbol* func = &functionSymbols[funcIndex];
      
      if(!func->hasReturnValue) {
        CompileError(value.line, "Function '%s' does not return a value", value.value);
      }
      
      if(func->returnsArray) {
        // Array-returning function: only valid here when immediately
        // indexed, e.g. "print buildArray()[0];" -- there's nothing sensible
        // to print for a whole array at once.
        FunctionCallResult call = ParseFunctionCallArgs(funcIndex, value);
        
        if(call.next.type != TOKEN_LBRACKET) {
          CompileError(call.next.line, "Function '%s' returns an array and must be indexed, e.g. %s()[0]", value.value, value.value);
        }
        
        ExprResult idxExpr = ParseNumericExpression(LexerNext());
        
        AdaptDictReadToInt(&idxExpr);
        
        if(idxExpr.type != VAR_INT) {
          CompileError(value.line, "Array index must be an int");
        }
        
        if(idxExpr.next.type != TOKEN_RBRACKET) {
          CompileError(idxExpr.next.line, "Expected ]");
        }
        
        Token semicolon = LexerNext();
        
        if(semicolon.type != TOKEN_SEMICOLON) {
          CompileError(semicolon.line, "Expected ;");
        }
        
        if(func->returnType == VAR_STR) {
          Instruction indexInstr = {0};
          
          indexInstr.opcode = OP_INDEX_RETURNED_STR_ARR;
          indexInstr.line = value.line;
          
          EmitInstruction(indexInstr);
          
          Instruction printInstruction = {0};
          
          printInstruction.opcode = OP_PRINT_STRING_VALUE;
          printInstruction.line = value.line;
          
          EmitInstruction(printInstruction);
        } else {
          Instruction indexInstr = {0};
          
          indexInstr.opcode = OP_INDEX_RETURNED_ARR;
          indexInstr.line = value.line;
          
          EmitInstruction(indexInstr);
          
          Instruction printInstruction = {0};
          
          printInstruction.opcode = OP_PRINT_VALUE;
          printInstruction.valueType = func->returnType;
          printInstruction.propagateNone = 1;
          printInstruction.line = value.line;
          
          EmitInstruction(printInstruction);
        }
        
        return LexerNext();
      }
      
      FunctionCallResult call = ParseFunctionCallArgs(funcIndex, value);
      
      if(call.next.type != TOKEN_SEMICOLON) {
        CompileError(call.next.line, "Expected ;");
      }
      
      if(call.returnType == VAR_DICT) {
        Instruction printDict = {0};
        
        printDict.opcode = OP_DICT_PRINT_ALL;
        printDict.viaRef = 1;
        printDict.line = value.line;
        
        EmitInstruction(printDict);
        
        return LexerNext();
      }
      
      Instruction printInstruction = {0};
      
      if(call.returnType == VAR_STR) {
        printInstruction.opcode = OP_PRINT_STRING_VALUE;
      } else {
        printInstruction.opcode = OP_PRINT_VALUE;
        printInstruction.valueType = call.returnType;
        printInstruction.propagateNone = 1;
      }
      
      printInstruction.line = value.line;
      
      EmitInstruction(printInstruction);
      
      return LexerNext();
    }
    
    int index = FindSymbol(value.value);
    
    if(index != -1 && symbols[index].type == VAR_DICT) {
      DictAccess access = ParseDictAccess(value, afterName);
      
      // print dict; writes the whole dictionary
      if(!access.hasKey) {
        if(access.next.type != TOKEN_SEMICOLON) {
          CompileError(access.next.line, "Expected ;");
        }
        
        DictAccessToRef(&access, value.line);
        
        EmitInstruction(MakeDictInstruction(OP_DICT_PRINT_ALL, &access, value.line));
        
        return LexerNext();
      }
      
      // print dict["key"]; writes the entry as whatever type it holds
      if(access.next.type == TOKEN_SEMICOLON) {
        EmitInstruction(MakeDictInstruction(OP_DICT_PRINT_VALUE, &access, value.line));
        
        return LexerNext();
      }
      
      // print dict["a"] + 1; an expression that starts with an entry
      Instruction get = MakeDictInstruction(OP_DICT_GET_NUM, &access, value.line);
      
      get.valueType = VAR_FLOAT;
      
      EmitInstruction(get);
      
      ExprResult math = {0};
      
      math.next = access.next;
      math.type = VAR_FLOAT;
      math.fromDict = 1;
      
      math = ParseNumericTermTail(math);
      math = ParseNumericExpressionTail(math);
      
      if(math.next.type != TOKEN_SEMICOLON) {
        CompileError(math.next.line, "Expected ;");
      }
      
      Instruction printMath = {0};
      
      printMath.opcode = OP_PRINT_VALUE;
      printMath.valueType = math.type;
      printMath.dictOp = math.fromDict && math.type == VAR_FLOAT ? 1 : 0;
      
      EmitInstruction(printMath);
      
      return LexerNext();
    }
    
    if(index != -1 && symbols[index].type == VAR_STR) {
      // Print string variable, optionally an array element
      Token next = ParseArrayIndex(index, value, afterName);
      
      if(next.type != TOKEN_SEMICOLON) {
        CompileError(next.line, "Expected ;");
      }
      
      Instruction instruction = {0};
      
      instruction.opcode = OP_PRINT_STR_VAR;
      instruction.varIndex = index;
      instruction.isLocal = symbols[index].isLocal;
      instruction.destIsArray = symbols[index].isArray;
      instruction.line = value.line;
      
      EmitInstruction(instruction);
      
      return LexerNext();
    }
    
    if(index != -1 && symbols[index].type == VAR_BOOL) {
      // Print bool variable, optionally an array element
      Token next = ParseArrayIndex(index, value, afterName);
      
      if(next.type != TOKEN_SEMICOLON) {
        CompileError(next.line, "Expected ;");
      }
      
      Instruction pushInstruction = {0};
      
      pushInstruction.opcode = symbols[index].isArray ? OP_PUSH_ARR : OP_PUSH_VAR;
      pushInstruction.varIndex = index;
      pushInstruction.isLocal = symbols[index].isLocal;
      pushInstruction.line = value.line;
      
      EmitInstruction(pushInstruction);
      
      Instruction printInstruction = {0};
      
      printInstruction.opcode = OP_PRINT_VALUE;
      printInstruction.valueType = VAR_BOOL;
      printInstruction.propagateNone = 1;
      
      EmitInstruction(printInstruction);
      
      return LexerNext();
    }
    
    // Int or float variable (possibly indexed), or an expression starting with an identifier
    int valueStart = bytecodeCount;
    ExprResult result = ParseNumericIdentifier(value, afterName);
    
    // Continue parsing any following * / + - operators, exactly like a
    // normal numeric expression would (ParseNumericIdentifier only covers
    // the single leading term).
    result = ParseNumericTermTail(result);
    result = ParseNumericExpressionTail(result);
    
    int valueEnd = bytecodeCount;
    
    if(result.next.type != TOKEN_SEMICOLON) {
      CompileError(result.next.line, "Expected ;");
    }
    
    int isBare = valueEnd > valueStart &&
      (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
     bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
         bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
         bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
    
    Instruction instruction = {0};
    
    instruction.opcode = OP_PRINT_VALUE;
    instruction.valueType = result.type;
    instruction.propagateNone = isBare;
    
    EmitInstruction(instruction);
    
    return LexerNext();
  }
  
  // Number, float literal, conversion call, or parenthesized expression
  int valueStart = bytecodeCount;
  ExprResult result = ParseNumericExpression(value);
  int valueEnd = bytecodeCount;
  
  if(result.next.type != TOKEN_SEMICOLON) {
    CompileError(result.next.line, "Expected ;");
  }
  
  Instruction instruction = {0};
  
  instruction.opcode = OP_PRINT_VALUE;
  instruction.valueType = result.type;
  instruction.propagateNone = valueEnd > valueStart &&
    (bytecode[valueEnd - 1].opcode == OP_PUSH_VAR || bytecode[valueEnd - 1].opcode == OP_PUSH_ARR ||
     bytecode[valueEnd - 1].opcode == OP_CALL || bytecode[valueEnd - 1].opcode == OP_CALL_BUILTIN ||
     bytecode[valueEnd - 1].opcode == OP_CALL_NATIVE ||
     bytecode[valueEnd - 1].opcode == OP_DICT_GET_NUM);
  
  EmitInstruction(instruction);
  
  return LexerNext();
}

// Parse a function's whole parameter list, from just after the opening '('.
// Emits the parameter-binding declare instructions in REVERSE parameter
// order, so they correctly unwind the arguments the caller pushed/staged in
// natural left-to-right order (last argument ends up on top, so it must be
// the first one bound). Returns the token after the closing ')'.
Token ParseParameterList(FunctionSymbol* func, Token afterParen) {
  int localCapacity = 8;
  Token* names = malloc((size_t) localCapacity * sizeof(Token));
  int* strSizes = malloc((size_t) localCapacity * sizeof(int));

  if(names == NULL || strSizes == NULL) {
    free(names);
    free(strSizes);
    ParserOutOfMemory();
  }
  
  if(afterParen.type == TOKEN_RPAREN) {
    free(names);
    free(strSizes);
    return LexerNext();
  }
  
  Token token = afterParen;
  
  while(1) {
    Token varKeyword = token;
    
    if(varKeyword.type != TOKEN_KW_VAR) {
      CompileError(varKeyword.line, "Expected 'var'");
    }
    
    Token typeToken = LexerNext();
    VarType paramType;
    
    if(typeToken.type == TOKEN_TYPE_INT) {
      paramType = VAR_INT;
    } else if(typeToken.type == TOKEN_TYPE_FLOAT) {
      paramType = VAR_FLOAT;
    } else if(typeToken.type == TOKEN_TYPE_STR) {
      paramType = VAR_STR;
    } else if(typeToken.type == TOKEN_TYPE_BOOL) {
      paramType = VAR_BOOL;
    } else if(typeToken.type == TOKEN_TYPE_DICT) {
      paramType = VAR_DICT;
    } else {
      CompileError(typeToken.line, "Expected type");
    }
    
    Token afterType = LexerNext();
    int strSize = 0;
    
    if(paramType == VAR_STR && afterType.type == TOKEN_LBRACKET) {
      Token sizeToken = LexerNext();
      
      if(sizeToken.type != TOKEN_LIT_NUMBER) {
        CompileError(sizeToken.line, "Expected string size");
      }
      
      strSize = ParsePositiveSize(sizeToken, "String size");
      
      Token closeBracket = LexerNext();
      
      if(closeBracket.type != TOKEN_RBRACKET) {
        CompileError(closeBracket.line, "Expected ]");
      }
      
      afterType = LexerNext();
    }
    
    Token name = afterType;
    
    if(name.type == TOKEN_ERROR) {
      CompileError(name.line, "%s", name.value);
    }
    
    if(name.type != TOKEN_IDENTIFIER) {
      CompileError(name.line, "Expected parameter name");
    }
    
    if(func->paramCount >= func->paramCapacity) {
      int newCapacity = func->paramCapacity == 0 ? 8 : func->paramCapacity * 2;
      VarType* newTypes = realloc(func->paramTypes, (size_t) newCapacity * sizeof(VarType));
      int* newVarIndex = realloc(func->paramVarIndex, (size_t) newCapacity * sizeof(int));
      int* newStrSize = realloc(func->paramStrSize, (size_t) newCapacity * sizeof(int));
      int* newIsArray = realloc(func->paramIsArray, (size_t) newCapacity * sizeof(int));
      int* newArraySize = realloc(func->paramArraySize, (size_t) newCapacity * sizeof(int));

      if(newTypes == NULL || newVarIndex == NULL || newStrSize == NULL || newIsArray == NULL || newArraySize == NULL) {
        free(names);
        free(strSizes);
        if(newTypes != NULL) func->paramTypes = newTypes;
        if(newVarIndex != NULL) func->paramVarIndex = newVarIndex;
        if(newStrSize != NULL) func->paramStrSize = newStrSize;
        if(newIsArray != NULL) func->paramIsArray = newIsArray;
        if(newArraySize != NULL) func->paramArraySize = newArraySize;
        ParserOutOfMemory();
      }

      func->paramCapacity = newCapacity;
      func->paramTypes = newTypes;
      func->paramVarIndex = newVarIndex;
      func->paramStrSize = newStrSize;
      func->paramIsArray = newIsArray;
      func->paramArraySize = newArraySize;
    }
    
    if(func->paramCount >= localCapacity) {
      int newCapacity = localCapacity * 2;
      Token* newNames = realloc(names, (size_t) newCapacity * sizeof(Token));
      int* newStrSizes = realloc(strSizes, (size_t) newCapacity * sizeof(int));

      if(newNames == NULL || newStrSizes == NULL) {
        free(newNames ? newNames : names);
        free(newStrSizes ? newStrSizes : strSizes);
        ParserOutOfMemory();
      }

      localCapacity = newCapacity;
      names = newNames;
      strSizes = newStrSizes;
    }
    
    // Optional "[size]" right after the name marks this as an array
    // parameter, same ordering as a normal array declaration.
    Token afterName = LexerNext();
    int isArrayParam = 0;
    int arraySize = 0;
    
    if(afterName.type == TOKEN_LBRACKET) {
      if(paramType == VAR_DICT) {
        CompileError(afterName.line, "A dictionary parameter cannot be an array");
      }
      
      Token sizeToken = LexerNext();
      
      if(sizeToken.type != TOKEN_LIT_NUMBER) {
        CompileError(sizeToken.line, "Expected array size");
      }
      
      arraySize = ParsePositiveSize(sizeToken, "Array size");
      
      Token closeBracket = LexerNext();
      
      if(closeBracket.type != TOKEN_RBRACKET) {
        CompileError(closeBracket.line, "Expected ]");
      }
      
      isArrayParam = 1;
      afterName = LexerNext();
    }
    
    int index = DeclareSymbol(name.value, paramType, isArrayParam, isArrayParam ? arraySize : 1, strSize, name.line);
    
    func->paramTypes[func->paramCount] = paramType;
    func->paramVarIndex[func->paramCount] = index;
    func->paramStrSize[func->paramCount] = strSize;
    func->paramIsArray[func->paramCount] = isArrayParam;
    func->paramArraySize[func->paramCount] = arraySize;
    
    names[func->paramCount] = name;
    strSizes[func->paramCount] = strSize;
    
    func->paramCount++;
    
    Token afterParam = afterName;
    
    if(afterParam.type == TOKEN_COMMA) {
      token = LexerNext();
      continue;
    }
    
    if(afterParam.type == TOKEN_RPAREN) {
      break;
    }
    
    CompileError(afterParam.line, "Expected , or )");
  }
  
  // Emit parameter-binding declares in reverse order (see function comment)
  for(int i = func->paramCount - 1; i >= 0; i--) {
    Instruction declareInstr = {0};
    
    declareInstr.opcode = (func->paramTypes[i] == VAR_INT) ? OP_DECLARE_INT :
                           (func->paramTypes[i] == VAR_FLOAT) ? OP_DECLARE_FLOAT :
                           (func->paramTypes[i] == VAR_BOOL) ? OP_DECLARE_BOOL :
                           (func->paramTypes[i] == VAR_DICT) ? OP_DECLARE_DICT : OP_DECLARE_STR;
    declareInstr.varIndex = func->paramVarIndex[i];
    declareInstr.isLocal = 1;
    declareInstr.strSize = strSizes[i];
    declareInstr.line = names[i].line;
    
    if(func->paramIsArray[i]) {
      declareInstr.isArray = 1;
      declareInstr.arraySize = func->paramArraySize[i];
      // Every call site (list literal, broadcast, or existing-array form)
      // stages exactly 'arraySize' values in order before the call, whatever
      // form was actually written -- see ParseArrayArgument. This declare
      // just always pops that many values back out.
      declareInstr.arrayBindMode = 1;
    } else if(func->paramTypes[i] == VAR_STR) {
      declareInstr.sourceFromArgStack = 1;
      declareInstr.srcVarIndex = -1;
    } else if(func->paramTypes[i] == VAR_DICT) {
      // The caller leaves a copy of the dictionary on the dictionary
      // reference stack, this declare takes it
      declareInstr.sourceFromArgStack = 1;
    }
    
    declareInstr.text = names[i].value;
    
    EmitInstruction(declareInstr);
  }
  
  free(names);
  free(strSizes);
  
  return LexerNext();
}

// True if no reachable control-flow path through the function's bytecode
// [start, end) can reach 'end' (the end of the body) without executing a
// return. A trailing 'if' with returns in both branches can emit a jump to
// 'end' that is never actually taken, so reachability is checked instead of
// just scanning jump targets.
int FunctionAlwaysReturns(int start, int end) {
  if(end <= start) {
    return 0;
  }
  
  int count = end - start + 1;
  unsigned char* reached = calloc((size_t) count, 1);
  int* work = malloc((size_t) count * sizeof(int));
  
  if(reached == NULL || work == NULL) {
    free(reached);
    free(work);
    ParserOutOfMemory();
  }
  
  int workTop = 0;
  int fallsThrough = 0;
  
  work[workTop++] = start;
  reached[0] = 1;
  
  while(workTop > 0) {
    int pc = work[--workTop];
    
    if(pc >= end) {
      fallsThrough = 1;
      break;
    }
    
    Instruction* instr = &bytecode[pc];
    
    if(instr->opcode == OP_RETURN || instr->opcode == OP_RETURN_ARR || instr->opcode == OP_RETURN_STR_ARR) {
      continue;
    }
    
    int targets[2];
    int targetCount = 1;
    
    targets[0] = pc + 1;
    
    if(instr->opcode == OP_JUMP) {
      targets[0] = instr->jumpTarget;
    } else if(instr->opcode == OP_JUMP_IF_FALSE) {
      targets[1] = instr->jumpTarget;
      targetCount = 2;
    }
    
    for(int i = 0; i < targetCount; i++) {
      int target = targets[i];
      
      if(target < start || target > end) {
        fallsThrough = 1;
        break;
      }
      
      int slot = target - start;
      
      if(!reached[slot]) {
        reached[slot] = 1;
        work[workTop++] = target;
      }
    }
    
    if(fallsThrough) {
      break;
    }
  }
  
  free(reached);
  free(work);
  
  return !fallsThrough;
}

// Parse a function definition: 'function name(params) = body'. The
// function's name is registered (and its body's bytecode start location
// known) before its own body is parsed, so it can call itself recursively.
// Return type is inferred entirely from its own 'return' statements (see
// ParseReturnStatement); no annotation is written or read here.
Token ParseFunctionDefinition(Token functionToken) {
  Token name = LexerNext();
  
  if(name.type == TOKEN_ERROR) {
    CompileError(name.line, "%s", name.value);
  }
  
  if(name.type != TOKEN_IDENTIFIER) {
    CompileError(name.line, "Expected function name");
  }
  
  if(FindFunction(name.value) != -1) {
    CompileError(name.line, "Function '%s' already declared", name.value);
  }
  
  if(functionSymbolCount >= functionSymbolCapacity) {
    int newCapacity = functionSymbolCapacity == 0 ? 16 : functionSymbolCapacity * 2;
    FunctionSymbol* newSymbols = realloc(functionSymbols, (size_t) newCapacity * sizeof(FunctionSymbol));

    if(newSymbols == NULL) {
      ParserOutOfMemory();
    }

    functionSymbolCapacity = newCapacity;
    functionSymbols = newSymbols;
  }
  
  Token lparen = LexerNext();
  
  if(lparen.type != TOKEN_LPAREN) {
    CompileError(lparen.line, "Expected (");
  }
  
  int funcIndex = functionSymbolCount++;
  FunctionSymbol* func = &functionSymbols[funcIndex];
  
  memset(func, 0, sizeof(FunctionSymbol));
  strncpy(func->name, name.value, TOKEN_MAX_LEN - 1);
  func->name[TOKEN_MAX_LEN - 1] = '\0';
  
  // Skip over the function's own body during normal top-to-bottom execution;
  // it only ever runs when actually called. Backpatched below, once the
  // body's end is known.
  Instruction skipJump = {0};
  
  skipJump.opcode = OP_JUMP;
  skipJump.line = name.line;
  
  int skipJumpIndex = EmitInstruction(skipJump);
  
  insideFunctionBody = 1;
  currentFunctionIndex = funcIndex;
  
  PushScope(name.line);
  
  Token afterParen = LexerNext();
  
  // bodyStart must point at the very first parameter-binding instruction
  // (about to be emitted by ParseParameterList below), not at the user's own
  // body statements after it -- otherwise OP_CALL would jump straight past
  // parameter binding entirely.
  func->bodyStart = bytecodeCount;
  
  Token afterParams = ParseParameterList(func, afterParen);
  
  if(afterParams.type != TOKEN_OP_ASSIGN) {
    CompileError(afterParams.line, "Expected =");
  }
  
  Token afterBlock = ParseBlock(LexerNext(), functionToken.column, afterParams.line);
  
  // Fix up any bare 'return;' compiled before the return kind was known. An
  // array or dictionary has no NONE representation on its own return stack,
  // so those kinds cannot be produced by a bare 'return;' either.
  for(int i = 0; i < func->pendingBareReturnCount; i++) {
    int idx = func->pendingBareReturns[i];
    
    if(func->hasReturnValue && func->returnsArray) {
      CompileError(func->pendingBareReturnLines[i],
        "Function '%s' returns an array and cannot use a bare 'return;'", func->name);
    }
    
    if(func->hasReturnValue && func->returnType == VAR_DICT) {
      CompileError(func->pendingBareReturnLines[i],
        "Function '%s' returns a dictionary and cannot use a bare 'return;'", func->name);
    }
    
    if(func->hasReturnValue && func->returnType == VAR_STR) {
      bytecode[idx].opcode = OP_PUSH_STRING_VALUE;
      bytecode[idx].storeNone = 1;
    } else {
      bytecode[idx].opcode = OP_PUSH_NUMBER;
      bytecode[idx].numberValue = 0;
      bytecode[idx].storeNone = 1;
    }
  }
  
  Instruction lastInstr = bytecode[bytecodeCount - 1];
  int alwaysReturns = FunctionAlwaysReturns(func->bodyStart, bytecodeCount);
  
  // A function returning an array or a dictionary must return one on every
  // path -- there's no such thing as an "array NONE" or "dict NONE" to fall
  // back on implicitly.
  if(func->hasReturnValue && func->returnsArray) {
    if((lastInstr.opcode != OP_RETURN_ARR && lastInstr.opcode != OP_RETURN_STR_ARR) || !alwaysReturns) {
      CompileError(afterParams.line, "Function '%s' returns an array but might not return one on every path", func->name);
    }
  } else if(func->hasReturnValue && func->returnType == VAR_DICT) {
    if(lastInstr.opcode != OP_RETURN || !alwaysReturns) {
      CompileError(afterParams.line, "Function '%s' returns a dictionary but might not return one on every path", func->name);
    }
  } else {
    // Implicit 'return NONE;' in case a code path falls off the end of the
    // body without an explicit return.
    Instruction implicitReturn = {0};
    
    implicitReturn.opcode = OP_RETURN;
    implicitReturn.line = afterParams.line;
    
    if(func->hasReturnValue) {
      Instruction pushNone = {0};
      
      pushNone.line = afterParams.line;
      
      if(func->returnType == VAR_STR) {
        pushNone.opcode = OP_PUSH_STRING_VALUE;
        pushNone.storeNone = 1;
      } else {
        pushNone.opcode = OP_PUSH_NUMBER;
        pushNone.numberValue = 0;
        pushNone.storeNone = 1;
      }
      
      EmitInstruction(pushNone);
    }
    
    EmitInstruction(implicitReturn);
  }
  
  PopScope();
  
  insideFunctionBody = 0;
  currentFunctionIndex = -1;
  
  // Now that the function's return kind is fully known, check whether any
  // self-recursive call made earlier (while that kind wasn't known yet) was
  // optimistically compiled as a plain int/float/bool value -- see
  // ParseFunctionCallArgs. That guess was fine if the function does end up
  // returning a plain value; it was wrong if the function turns out void
  // (nothing was ever pushed to use) or returns a string/array/dictionary
  // (a different stack than the one that guess assumed), so reject those.
  if(func->hadTentativeSelfCall) {
    if(!func->hasReturnValue) {
      CompileError(func->tentativeSelfCallLine,
        "Function '%s' calls itself as if it returns a value, but never actually "
        "returns one; add a 'return <value>;' or remove the recursive call", name.value);
    } else if(func->returnType == VAR_STR) {
      CompileError(func->tentativeSelfCallLine,
        "Function '%s' returns a string, so its recursive call must come after "
        "its first 'return \"...\";' with a value", name.value);
    } else if(func->returnsArray || func->returnType == VAR_DICT) {
      CompileError(func->tentativeSelfCallLine,
        "Function '%s' returns an array or dictionary, so its recursive call "
        "must come after its first typed 'return';", name.value);
    }
  }
  
  skipJump.jumpTarget = bytecodeCount;
  bytecode[skipJumpIndex] = skipJump;
  
  return afterBlock;
}

// Parse a 'return' statement. Return type is inferred from the expression's
// type: the first typed return fixes the function's return kind; a later
// typed return must match (int/float widen to float, like everywhere else in
// this language; bool/str must match exactly). A bare 'return;' contributes
// no type information by itself -- if the function's kind isn't known yet
// when this bare return is compiled, a placeholder is recorded and fixed up
// once (if) a later typed return resolves it (see ParseFunctionDefinition).
Token ParseReturnStatement(Token returnToken) {
  if(currentFunctionIndex == -1) {
    CompileError(returnToken.line, "'return' can only be used inside a function");
  }
  
  FunctionSymbol* func = &functionSymbols[currentFunctionIndex];
  
  Token afterReturn = LexerNext();
  
  // 'return;' and 'return NONE;' behave identically: contribute NONE of
  // whatever the function's return kind eventually turns out to be, without
  // forcing any particular type.
  int isBareNoneReturn = afterReturn.type == TOKEN_SEMICOLON;
  Token semicolonAfterNone = {0};
  
  if(afterReturn.type == TOKEN_KW_NONE) {
    semicolonAfterNone = LexerNext();
    
    if(semicolonAfterNone.type == TOKEN_SEMICOLON) {
      isBareNoneReturn = 1;
    }
  }
  
  if(isBareNoneReturn) {
    if(func->hasReturnValue && func->returnsArray) {
      CompileError(returnToken.line, "Function '%s' returns an array and cannot use a bare 'return;'", func->name);
    }
    
    if(func->hasReturnValue && func->returnType == VAR_DICT) {
      CompileError(returnToken.line, "Function '%s' returns a dictionary and cannot use a bare 'return;'", func->name);
    }
    
    Instruction pushValue = {0};
    
    pushValue.line = returnToken.line;
    
    if(func->hasReturnValue) {
      if(func->returnType == VAR_STR) {
        pushValue.opcode = OP_PUSH_STRING_VALUE;
        pushValue.storeNone = 1;
      } else {
        pushValue.opcode = OP_PUSH_NUMBER;
        pushValue.numberValue = 0;
        pushValue.storeNone = 1;
      }
      
      EmitInstruction(pushValue);
    } else {
      // Not known yet: emit a numeric placeholder and remember to fix it up.
      pushValue.opcode = OP_PUSH_NUMBER;
      pushValue.numberValue = 0;
      pushValue.storeNone = 1;
      
      int idx = EmitInstruction(pushValue);
      
      if(func->pendingBareReturnCount >= func->pendingBareReturnCapacity) {
        int newCapacity = func->pendingBareReturnCapacity == 0 ? 8 : func->pendingBareReturnCapacity * 2;
        int* newReturns = realloc(func->pendingBareReturns, (size_t) newCapacity * sizeof(int));
        int* newLines = realloc(func->pendingBareReturnLines, (size_t) newCapacity * sizeof(int));

        if(newReturns == NULL || newLines == NULL) {
          if(newReturns != NULL) func->pendingBareReturns = newReturns;
          if(newLines != NULL) func->pendingBareReturnLines = newLines;
          ParserOutOfMemory();
        }

        func->pendingBareReturnCapacity = newCapacity;
        func->pendingBareReturns = newReturns;
        func->pendingBareReturnLines = newLines;
      }
      
      func->pendingBareReturns[func->pendingBareReturnCount] = idx;
      func->pendingBareReturnLines[func->pendingBareReturnCount] = returnToken.line;
      func->pendingBareReturnCount++;
    }
    
    Instruction ret = {0};
    
    ret.opcode = OP_RETURN;
    ret.line = returnToken.line;
    
    EmitInstruction(ret);
    
    return LexerNext();
  }
  
  // Decide which kind of value this return produces by peeking at the
  // leading token(s) -- there's no type keyword here to dispatch on like
  // 'var <type>' has, so infer from the expression itself.
  Token afterName = {0};
  int isFunctionCallLookingAtLparen = 0;
  
  if(afterReturn.type == TOKEN_IDENTIFIER) {
    afterName = LexerNext();
    isFunctionCallLookingAtLparen = (afterName.type == TOKEN_LPAREN);
  }
  
  // "return dict;" and "return {...};" return a whole dictionary (a copy of it).
  // "return dict["key"] + 1;" returns the entry read as a number, and a text
  // entry is returned with str(dict["key"]).
  int returnsWholeDict = afterReturn.type == TOKEN_LBRACE;
  
  if(afterReturn.type == TOKEN_IDENTIFIER && !isFunctionCallLookingAtLparen) {
    int dictIndex = FindSymbol(afterReturn.value);
    
    if(dictIndex != -1 && symbols[dictIndex].type == VAR_DICT) {
      if(symbols[dictIndex].isArray) {
        CompileError(returnToken.line, "An element of an array of dictionaries cannot be returned directly. Copy it into a dictionary variable first, like var dict item = %s[0]; return item;", afterReturn.value);
      }
      
      if(afterName.type != TOKEN_LBRACKET) {
        returnsWholeDict = 1;
      }
    }
  }
  
  if(returnsWholeDict) {
    if(func->hasReturnValue && func->returnType != VAR_DICT) {
      CompileError(returnToken.line, "Function '%s' returns inconsistent types", func->name);
    }
    
    if(!func->hasReturnValue) {
      func->hasReturnValue = 1;
      func->returnType = VAR_DICT;
    }
    
    Token afterDict;
    
    if(afterReturn.type == TOKEN_LBRACE) {
      Instruction fresh = {0};
      
      fresh.opcode = OP_DICT_REF_NEW;
      fresh.line = returnToken.line;
      
      EmitInstruction(fresh);
      
      afterDict = ParseDictLiteralBody();
    } else {
      DictAccess whole = ParseDictAccess(afterReturn, afterName);
      
      DictAccessToRef(&whole, returnToken.line);
      
      afterDict = whole.next;
    }
    
    // The copy is made before the function's own variables are freed
    Instruction clone = {0};
    
    clone.opcode = OP_DICT_REF_CLONE;
    clone.line = returnToken.line;
    
    EmitInstruction(clone);
    
    ExpectTerminator(afterDict, TOKEN_SEMICOLON);
    
    Instruction ret = {0};
    
    ret.opcode = OP_RETURN;
    ret.line = returnToken.line;
    
    EmitInstruction(ret);
    
    return LexerNext();
  }
  
  // "return someArray;" -- a bare array variable, not indexed. If it were
  // indexed ("return arr[0];") that's just a normal scalar return instead,
  // handled by the regular paths below.
  if(afterReturn.type == TOKEN_IDENTIFIER && !isFunctionCallLookingAtLparen &&
     afterName.type != TOKEN_LBRACKET) {
    int index = FindSymbol(afterReturn.value);
    
    if(index != -1 && symbols[index].isArray) {
      if(func->hasReturnValue && !func->returnsArray) {
        CompileError(returnToken.line, "Function '%s' returns inconsistent types", func->name);
      }
      
      if(func->returnsArray) {
        if(symbols[index].type != func->returnType || symbols[index].arraySize != func->returnArraySize) {
          CompileError(returnToken.line, "Function '%s' must always return an array of the same type and size", func->name);
        }
      } else {
        func->hasReturnValue = 1;
        func->returnsArray = 1;
        func->returnType = symbols[index].type;
        func->returnArraySize = symbols[index].arraySize;
        func->returnStrSize = symbols[index].strSize;
      }
      
      if(afterName.type != TOKEN_SEMICOLON) {
        CompileError(afterName.line, "Expected ;");
      }
      
      Instruction ret = {0};
      
      ret.opcode = (symbols[index].type == VAR_STR) ? OP_RETURN_STR_ARR : OP_RETURN_ARR;
      ret.varIndex = index;
      ret.isLocal = symbols[index].isLocal;
      ret.line = returnToken.line;
      
      EmitInstruction(ret);
      
      return LexerNext();
    }
  }
  
  int isStringReturn =
    afterReturn.type == TOKEN_LIT_STRING ||
    afterReturn.type == TOKEN_KW_FORMAT ||
    afterReturn.type == TOKEN_TYPE_STR ||
    (afterReturn.type == TOKEN_IDENTIFIER && !isFunctionCallLookingAtLparen &&
      FindSymbol(afterReturn.value) != -1 && symbols[FindSymbol(afterReturn.value)].type == VAR_STR) ||
    (isFunctionCallLookingAtLparen && FindFunction(afterReturn.value) != -1 &&
      functionSymbols[FindFunction(afterReturn.value)].hasReturnValue &&
      !functionSymbols[FindFunction(afterReturn.value)].returnsArray &&
      functionSymbols[FindFunction(afterReturn.value)].returnType == VAR_STR) ||
    (isFunctionCallLookingAtLparen && FindBuiltin(afterReturn.value) != -1 &&
      builtinTable[FindBuiltin(afterReturn.value)].returnKind == RET_STR);
  
  VarType returnedType;
  Token afterExpr;
  
  if(isStringReturn) {
    StringResult value = {0};
    
    if(isFunctionCallLookingAtLparen && FindBuiltin(afterReturn.value) != -1) {
      BuiltinCallResult call = ParseBuiltinCall(FindBuiltin(afterReturn.value), afterReturn);
      
      value.next = call.next;
      value.srcVarIndex = -1;
      value.sourceFromArgStack = 1;
    } else if(isFunctionCallLookingAtLparen) {
      int funcIndex = FindFunction(afterReturn.value);
      FunctionCallResult call = ParseFunctionCallArgs(funcIndex, afterReturn);
      
      value.next = call.next;
      value.srcVarIndex = -1;
      value.sourceFromArgStack = 1;
    } else if(afterReturn.type == TOKEN_IDENTIFIER) {
      int index = FindSymbol(afterReturn.value);
      
      value.next = ParseArrayIndex(index, afterReturn, afterName);
      value.srcVarIndex = index;
      value.srcIsArray = symbols[index].isArray;
      value.srcIsLocal = symbols[index].isLocal;
    } else {
      value = ParseStringValue(afterReturn);
    }
    
    returnedType = VAR_STR;
    afterExpr = value.next;
    
    if(!func->hasReturnValue) {
      func->hasReturnValue = 1;
      func->returnType = VAR_STR;
    } else if(func->returnsArray || func->returnType != VAR_STR) {
      CompileError(returnToken.line, "Function '%s' returns inconsistent types", func->name);
    }
    
    Instruction pushValue = {0};
    
    pushValue.opcode = OP_PUSH_STRING_VALUE;
    pushValue.storeNone = value.isNoneLiteral;
    pushValue.srcVarIndex = value.srcVarIndex;
    pushValue.srcIsArray = value.srcIsArray;
    pushValue.srcIsLocal = value.srcIsLocal;
    pushValue.sourceFromArgStack = value.sourceFromArgStack;
    pushValue.sourceFromReturnedArrIndex = value.sourceFromReturnedArrIndex;
    pushValue.line = returnToken.line;
    
    pushValue.stringLiteral = value.literal;
    
    EmitInstruction(pushValue);
  } else {
    // Not a string: build the leading operand (numeric, bool variable,
    // function call, or a fully bracketed/negated sub-expression), then run
    // it through the exact same comparison/and/or/not grammar 'if'/'while'
    // use, so things like 'return a > b and c < d;' or
    // 'return not isValid();' work correctly, not just bare values.
    int leftStart = bytecodeCount;
    CondResult condResult = {0};
    
    if(afterReturn.type == TOKEN_KW_NOT) {
      condResult = ParseNotExpr(afterReturn);
    } else if(isFunctionCallLookingAtLparen && strcmp(afterReturn.value, "len") == 0) {
      ExprResult numResult = ParseLenCall(afterReturn);
      
      numResult = ParseNumericTermTail(numResult);
      numResult = ParseNumericExpressionTail(numResult);
      
      condResult.next = numResult.next;
      condResult.type = numResult.type;
    } else if(isFunctionCallLookingAtLparen && FindBuiltin(afterReturn.value) != -1 &&
              builtinTable[FindBuiltin(afterReturn.value)].returnKind != RET_STR) {
      BuiltinCallResult call = ParseBuiltinCall(FindBuiltin(afterReturn.value), afterReturn);
      
      ExprResult numResult = {0};
      
      numResult.next = call.next;
      numResult.type = call.type;
      
      numResult = ParseNumericTermTail(numResult);
      numResult = ParseNumericExpressionTail(numResult);
      
      condResult.next = numResult.next;
      condResult.type = numResult.type;
    } else if(isFunctionCallLookingAtLparen) {
      int funcIndex = FindFunction(afterReturn.value);
      
      if(funcIndex == -1) {
        CompileError(afterReturn.line, "Undefined function \"%s\"", afterReturn.value);
      }
      
      if(!CanUseCallAsScalarValue(funcIndex, afterReturn.line)) {
        CompileError(afterReturn.line, "Function '%s' does not return a numeric/bool value", afterReturn.value);
      }
      
      FunctionCallResult call = ParseFunctionCallArgs(funcIndex, afterReturn);
      
      ExprResult numResult = {0};
      
      numResult.next = call.next;
      numResult.type = call.returnType;
      
      numResult = ParseNumericTermTail(numResult);
      numResult = ParseNumericExpressionTail(numResult);
      
      condResult.next = numResult.next;
      condResult.type = numResult.type;
    } else if(afterReturn.type == TOKEN_IDENTIFIER) {
      int index = FindSymbol(afterReturn.value);
      
      if(index != -1 && symbols[index].type == VAR_BOOL) {
        Token afterIdx = ParseArrayIndex(index, afterReturn, afterName);
        
        Instruction push = {0};
        
        push.opcode = symbols[index].isArray ? OP_PUSH_ARR : OP_PUSH_VAR;
        push.varIndex = index;
        push.isLocal = symbols[index].isLocal;
        push.line = afterReturn.line;
        
        EmitInstruction(push);
        
        condResult.next = afterIdx;
        condResult.type = VAR_BOOL;
      } else {
        // int/float identifier: parse the leading factor, then greedily
        // consume any trailing * / + - before treating it as ready for an
        // optional comparison (matches normal arithmetic precedence, e.g.
        // 'a + b > c' means '(a + b) > c').
        ExprResult numResult = ParseNumericIdentifier(afterReturn, afterName);
        
        numResult = ParseNumericTermTail(numResult);
        numResult = ParseNumericExpressionTail(numResult);
        
        condResult.next = numResult.next;
        condResult.type = numResult.type;
      }
    } else if(afterReturn.type == TOKEN_LPAREN || afterReturn.type == TOKEN_LIT_NUMBER ||
              afterReturn.type == TOKEN_OP_SUB || afterReturn.type == TOKEN_OP_ADD) {
      // Numeric leading term (parenthesized sub-expression, number literal,
      // or unary +/-): same reasoning as the identifier case above -- parse
      // it as a full numeric expression (so parens correctly support
      // trailing arithmetic like '(a + b) / 2.0'), then optionally compare.
      ExprResult numResult = ParseNumericFactor(afterReturn);
      
      numResult = ParseNumericTermTail(numResult);
      numResult = ParseNumericExpressionTail(numResult);
      
      condResult.next = numResult.next;
      condResult.type = numResult.type;
    } else {
      condResult = ParseConditionOperand(afterReturn);
    }
    
    int leftEnd = bytecodeCount;
    
    condResult = ParseComparisonTail(condResult, leftStart, leftEnd);
    condResult = ParseAndExprTail(condResult);
    condResult = ParseOrExprTail(condResult);
    
    returnedType = condResult.type;
    afterExpr = condResult.next;
    
    if(!func->hasReturnValue) {
      func->hasReturnValue = 1;
      func->returnType = returnedType;
    } else if(func->returnsArray) {
      CompileError(returnToken.line, "Function '%s' returns inconsistent types", func->name);
    } else if(func->returnType == VAR_INT && returnedType == VAR_FLOAT) {
      func->returnType = VAR_FLOAT;
    } else if(func->returnType == VAR_FLOAT && returnedType == VAR_INT) {
      // Already the wider type, fine
    } else if(func->returnType != returnedType) {
      CompileError(returnToken.line, "Function '%s' returns inconsistent types", func->name);
    }
  }
  
  ExpectTerminator(afterExpr, TOKEN_SEMICOLON);
  
  Instruction ret = {0};
  
  ret.opcode = OP_RETURN;
  ret.line = returnToken.line;
  
  EmitInstruction(ret);
  
  return LexerNext();
}

// Open a source file for module / library and register it. Returns its file id
// and puts its text in 'text', or returns -1 if the file was already included
// before: every file is only included once, which also stops files that
// include each other from looping forever.
int PrepareInclude(int line, char* openPath, char* displayName, char** text) {
  if(FindSourceFile(openPath) != -1) {
    return -1;
  }
  
  *text = ReadFileText(openPath);
  
  if(*text == NULL) {
    CompileError(line, "Cannot open file \"%s\"", displayName);
  }
  
  if(!SourceTextFits(*text)) {
    CompileError(line, "File \"%s\" has too many lines", displayName);
  }
  
  int fileId = AddSourceFile(openPath, displayName);
  
  if(fileId == -1) {
    CompileError(line, "Too many source files (the limit is %d)", MAX_SOURCE_FILES);
  }
  
  return fileId;
}

// Read the string and the ';' that follow module / library, and make sure the
// statement is not inside a function or a block. Returns the string token.
Token ParseIncludeArgument(Token keywordToken, char* keyword) {
  if(insideFunctionBody || scopeDepth > 0) {
    CompileError(keywordToken.line, "'%s' can only be used at the top level, not inside a function or a block", keyword);
  }
  
  Token argument = LexerNext();
  
  if(argument.type != TOKEN_LIT_STRING) {
    CompileError(argument.line, "Expected string after '%s'", keyword);
  }
  
  Token semicolon = LexerNext();
  
  if(semicolon.type != TOKEN_SEMICOLON) {
    CompileError(semicolon.line, "Expected ;");
  }
  
  return argument;
}

// Parse: module "file.ell";
// The file's code is placed right here, as if it was written in this spot.
// A relative path is relative to the file that has the module statement.
Token ParseModuleStatement(Token moduleToken) {
  Token pathToken = ParseIncludeArgument(moduleToken, "module");
  
  char* path = pathToken.value;
  
  // Locate the file next to the file that includes it
  int parentId = LocationFileId(moduleToken.line);
  
  char* openPath = path;
  char* displayName = path;
  
  if(!IsAbsolutePath(path)) {
    char* openDirectory = DirectoryOfPath(SourceOpenPath(parentId));
    char* displayDirectory = DirectoryOfPath(SourceDisplayName(parentId));
    
    char* joinedDisplay = JoinPath(displayDirectory, path);
    
    openPath = JoinPath(openDirectory, path);
    displayName = NormalizePath(joinedDisplay);
    
    free(joinedDisplay);
    free(openDirectory);
    free(displayDirectory);
  }
  
  char* text = NULL;
  int fileId = PrepareInclude(moduleToken.line, openPath, displayName, &text);
  
  if(fileId != -1) {
    LexerPushSource(text, fileId);
  }
  
  if(openPath != path) {
    free(openPath);
    free(displayName);
  }
  
  free(path);
  
  return LexerNext();
}

// Check that an optional field of library.json is a string
void CheckLibraryTextField(int line, char* libraryName, JsonValue* root, char* field) {
  JsonValue* value = JsonGet(root, field);
  
  if(value != NULL && value->type != JSON_STRING) {
    CompileError(line, "In library.json of library \"%s\": \"%s\" must be a string", libraryName, field);
  }
}

// True if 'name' is a word the language already uses (a keyword, or the name
// of a built-in function), so a plugin cannot take it
int IsReservedFunctionName(char* name) {
  static char* words[] = {
    "NONE", "and", "bool", "dict", "else", "exit", "false", "float", "for", "format",
    "function", "if", "input", "int", "library", "module", "not", "or",
    "print", "return", "str", "true", "var", "while", "sscanf", "split"
  };
  
  for(int i = 0; i < (int) (sizeof(words) / sizeof(words[0])); i++) {
    if(strcmp(words[i], name) == 0) {
      return 1;
    }
  }
  
  return FindBuiltin(name) != -1;
}

// Add the natives a plugin has just registered (the ones from 'first' up to
// PluginNativeCount()) to the function table, so EL code can call them like
// any other function.
void DeclarePluginNatives(int line, int first) {
  for(int i = first; i < PluginNativeCount(); i++) {
    const PluginNative* native = PluginNativeAt(i);
    
    if(IsReservedFunctionName(native->name)) {
      CompileError(line, "Plugin \"%s\" cannot add function '%s': that name is reserved by EL",
        PluginDisplayName(native->pluginIndex), native->name);
    }
    
    if(FindFunction(native->name) != -1) {
      CompileError(line, "Plugin \"%s\" cannot add function '%s': a function with that name is already declared",
        PluginDisplayName(native->pluginIndex), native->name);
    }
    
    if(functionSymbolCount >= functionSymbolCapacity) {
      int newCapacity = functionSymbolCapacity == 0 ? 16 : functionSymbolCapacity * 2;
      FunctionSymbol* newSymbols = realloc(functionSymbols, (size_t) newCapacity * sizeof(FunctionSymbol));

      if(newSymbols == NULL) {
        ParserOutOfMemory();
      }

      functionSymbolCapacity = newCapacity;
      functionSymbols = newSymbols;
    }
    
    FunctionSymbol* func = &functionSymbols[functionSymbolCount++];
    
    memset(func, 0, sizeof(FunctionSymbol));
    strncpy(func->name, native->name, TOKEN_MAX_LEN - 1);
    func->name[TOKEN_MAX_LEN - 1] = '\0';
    
    int slots = native->paramCount > 0 ? native->paramCount : 1;
    
    func->paramCount = native->paramCount;
    func->paramCapacity = slots;
    func->paramTypes = calloc((size_t) slots, sizeof(VarType));
    func->paramVarIndex = calloc((size_t) slots, sizeof(int));
    func->paramStrSize = calloc((size_t) slots, sizeof(int));
    func->paramIsArray = calloc((size_t) slots, sizeof(int));
    func->paramArraySize = calloc((size_t) slots, sizeof(int));

    if(func->paramTypes == NULL || func->paramVarIndex == NULL || func->paramStrSize == NULL || func->paramIsArray == NULL || func->paramArraySize == NULL) {
      free(func->paramTypes);
      free(func->paramVarIndex);
      free(func->paramStrSize);
      free(func->paramIsArray);
      free(func->paramArraySize);
      func->paramTypes = NULL;
      func->paramVarIndex = NULL;
      func->paramStrSize = NULL;
      func->paramIsArray = NULL;
      func->paramArraySize = NULL;
      ParserOutOfMemory();
    }
    
    for(int p = 0; p < native->paramCount; p++) {
      func->paramTypes[p] = native->paramTypes[p];
    }
    
    func->hasReturnValue = native->hasReturn;
    func->returnType = native->returnType;
    
    func->isNative = 1;
    func->nativeIndex = i;
  }
}

// Load the plugins listed in the "plugins" field of a library.json. An entry
// for another system (like a ".dll" on Linux) is skipped, so one library can
// list the plugin of every system it supports.
void LoadLibraryPlugins(int line, char* name, char* libraryDirectory, JsonValue* pluginList) {
  int forThisSystem = 0;
  
  for(int i = 0; i < pluginList->count; i++) {
    JsonValue* entry = pluginList->items[i];
    
    if(entry->type != JSON_STRING) {
      CompileError(line, "In library.json of library \"%s\": every item of \"plugins\" must be a string", name);
    }
    
    if(!IsSafeRelativePath(entry->string)) {
      CompileError(line, "In library.json of library \"%s\": plugin \"%s\" must be inside the library folder", name, entry->string);
    }
    
    for(char* c = entry->string; *c != '\0'; c++) {
      if(*c == '\\') {
        *c = '/';
      }
    }
    
    char* fileName = NULL;
    
    if(!PluginResolveFileName(entry->string, &fileName)) {
      continue;
    }
    
    forThisSystem++;
    
    char* openPath = JoinPath(libraryDirectory, fileName);
    char* displayBase = malloc(strlen("library/") + strlen(name) + 1);

    if(openPath == NULL || displayBase == NULL) {
      free(fileName);
      free(openPath);
      free(displayBase);
      ParserOutOfMemory();
    }
    
    sprintf(displayBase, "library/%s", name);
    
    char* displayName = JoinPath(displayBase, fileName);

    if(displayName == NULL) {
      free(fileName);
      free(openPath);
      free(displayBase);
      ParserOutOfMemory();
    }
    
    FILE* probe = fopen(openPath, "rb");
    
    if(probe == NULL) {
      char missing[512];
      snprintf(missing, sizeof(missing), "Plugin \"%s\" not found (expected %s)", displayName, openPath);
      free(fileName);
      free(openPath);
      free(displayBase);
      free(displayName);
      CompileError(line, "%s", missing);
    }
    
    fclose(probe);
    
    int first = 0;
    char error[512];
    
    int status = PluginLoad(openPath, displayName, &first, error, sizeof(error));
    
    if(status == PLUGIN_FAILED) {
      CompileError(line, "%s", error);
    }
    
    if(status == PLUGIN_LOADED) {
      DeclarePluginNatives(line, first);
    }
    
    free(fileName);
    free(openPath);
    free(displayBase);
    free(displayName);
  }
  
  if(forThisSystem == 0) {
    CompileError(line, "Library \"%s\" has no plugin for this system (\"plugins\" needs a \"%s\" file)", name, PluginPlatformExtension());
  }
}

// Parse: library "name";
// Finds the folder "library/name" next to the elvm executable, reads its
// library.json, and places the code of every file listed in "files" right
// here, in the order they are listed.
Token ParseLibraryStatement(Token libraryToken) {
  Token nameToken = ParseIncludeArgument(libraryToken, "library");
  
  char* name = nameToken.value;
  int line = nameToken.line;
  
  // The name becomes a folder name, so it must not lead anywhere else
  if(!IsValidLibraryName(name)) {
    CompileError(line, "Invalid library name \"%s\" (use only letters, digits, _ - and .)", name);
  }
  
  char* libraryDirectory = GetLibraryDirectory(name);
  char* jsonPath = JoinPath(libraryDirectory, "library.json");
  char* jsonText = ReadFileText(jsonPath);
  
  if(jsonText == NULL) {
    CompileError(line, "Library \"%s\" not found (expected %s)", name, jsonPath);
  }
  
  char error[256];
  JsonValue* root = JsonParse(jsonText, error, sizeof(error));
  
  free(jsonText);
  
  if(root == NULL) {
    CompileError(line, "Invalid library.json in library \"%s\" (%s)", name, error);
  }
  
  if(root->type != JSON_OBJECT) {
    CompileError(line, "In library.json of library \"%s\": expected a JSON object", name);
  }
  
  // Only "name" and "files" are needed, the rest is information about the library
  JsonValue* libraryName = JsonGet(root, "name");
  
  if(libraryName == NULL || libraryName->type != JSON_STRING) {
    CompileError(line, "In library.json of library \"%s\": missing \"name\" (a string)", name);
  }
  
  CheckLibraryTextField(line, name, root, "description");
  CheckLibraryTextField(line, name, root, "version");
  CheckLibraryTextField(line, name, root, "author");
  
  JsonValue* files = JsonGet(root, "files");
  JsonValue* pluginList = JsonGet(root, "plugins");
  
  if(pluginList != NULL && pluginList->type != JSON_ARRAY) {
    CompileError(line, "In library.json of library \"%s\": \"plugins\" must be a list", name);
  }
  
  int hasPlugins = pluginList != NULL && pluginList->count > 0;
  int fileCount = 0;
  
  if(files != NULL) {
    if(files->type != JSON_ARRAY) {
      CompileError(line, "In library.json of library \"%s\": \"files\" must be a list with at least one file", name);
    }
    
    fileCount = files->count;
  }
  
  // A library needs at least one file, or a plugin (a library can be only a plugin)
  if(fileCount == 0 && !hasPlugins) {
    CompileError(line, "In library.json of library \"%s\": \"files\" must be a list with at least one file", name);
  }
  
  // Plugins go first, so the files of the library can already call them
  if(hasPlugins) {
    LoadLibraryPlugins(line, name, libraryDirectory, pluginList);
  }
  
  char** texts = malloc((size_t) (fileCount > 0 ? fileCount : 1) * sizeof(char*));
  int* fileIds = malloc((size_t) (fileCount > 0 ? fileCount : 1) * sizeof(int));

  if(texts == NULL || fileIds == NULL) {
    free(texts);
    free(fileIds);
    free(jsonPath);
    free(libraryDirectory);
    JsonFree(root);
    ParserOutOfMemory();
  }
  int loaded = 0;
  
  for(int i = 0; i < fileCount; i++) {
    JsonValue* file = files->items[i];
    
    if(file->type != JSON_STRING) {
      CompileError(line, "In library.json of library \"%s\": every item of \"files\" must be a string", name);
    }
    
    // A library can only use files from inside its own folder
    if(!IsSafeRelativePath(file->string)) {
      CompileError(line, "In library.json of library \"%s\": file \"%s\" must be inside the library folder", name, file->string);
    }
    
    // Both separators are accepted, so a library written on Windows also works
    // on systems where '\\' is not a separator
    for(char* c = file->string; *c != '\0'; c++) {
      if(*c == '\\') {
        *c = '/';
      }
    }
    
    char* openPath = JoinPath(libraryDirectory, file->string);
    char* displayBase = malloc(strlen("library/") + strlen(name) + 1);

    if(openPath == NULL || displayBase == NULL) {
      free(openPath);
      free(displayBase);
      free(texts);
      free(fileIds);
      free(jsonPath);
      free(libraryDirectory);
      JsonFree(root);
      ParserOutOfMemory();
    }
    
    sprintf(displayBase, "library/%s", name);
    
    char* displayName = JoinPath(displayBase, file->string);

    if(displayName == NULL) {
      free(openPath);
      free(displayBase);
      free(texts);
      free(fileIds);
      free(jsonPath);
      free(libraryDirectory);
      JsonFree(root);
      ParserOutOfMemory();
    }
    
    int fileId = PrepareInclude(line, openPath, displayName, &texts[loaded]);
    
    if(fileId != -1) {
      fileIds[loaded] = fileId;
      loaded++;
    }
    
    free(openPath);
    free(displayBase);
    free(displayName);
  }
  
  // Files are read from the top of a stack, so the first file is added last
  for(int i = loaded - 1; i >= 0; i--) {
    LexerPushSource(texts[i], fileIds[i]);
  }
  
  free(texts);
  free(fileIds);
  free(libraryDirectory);
  free(jsonPath);
  
  JsonFree(root);
  
  free(name);
  
  return LexerNext();
}

// Parse one full statement, returning the lookahead token that follows it
Token ParseStatement(Token token) {
  if(token.type == TOKEN_ERROR) {
    CompileError(token.line, "%s", token.value);
  }
  
  if(token.type == TOKEN_KW_VAR) {
    return ParseVarDeclaration();
  }
  
  if(token.type == TOKEN_KW_EXIT) {
    Token semicolon = LexerNext();
    
    if(semicolon.type != TOKEN_SEMICOLON) {
      CompileError(semicolon.line, "Expected ;");
    }
    
    Instruction instruction = {0};
    instruction.opcode = OP_HALT;
    EmitInstruction(instruction);
    
    return LexerNext();
  }
  
  if(token.type == TOKEN_IDENTIFIER && strcmp(token.value, "sscanf") == 0) {
    Token afterName = LexerNext();
    
    if(afterName.type == TOKEN_LPAREN) {
      return ParseSscanfStatement(token);
    }
    
    return ParseIdentifierStatementFrom(token, afterName, TOKEN_SEMICOLON);
  }
  
  if(token.type == TOKEN_IDENTIFIER && strcmp(token.value, "split") == 0) {
    Token afterName = LexerNext();
    
    if(afterName.type == TOKEN_LPAREN) {
      return ParseSplitStatement(token);
    }
    
    return ParseIdentifierStatementFrom(token, afterName, TOKEN_SEMICOLON);
  }
  
  if(token.type == TOKEN_IDENTIFIER) {
    return ParseIdentifierStatement(token, TOKEN_SEMICOLON);
  }
  
  if(token.type == TOKEN_KW_PRINT) {
    return ParsePrintStatement();
  }
  
  if(token.type == TOKEN_KW_INPUT) {
    Token afterInput = LexerNext();
    
    if(afterInput.type == TOKEN_LIT_STRING) {
      Token afterLiteral = LexerNext();
      
      // input "<fmt>", var1, var2, ...; -- the literal is a parsing
      // template, not a displayed prompt. See ParseScanInputStatement.
      if(afterLiteral.type == TOKEN_COMMA) {
        return ParseScanInputStatement(afterInput);
      }
      
      // input "prompt"; -- unchanged: the literal is shown as a prompt,
      // then the line read is discarded, same as any other bare "input"
      // statement whose value isn't used.
      if(afterLiteral.type != TOKEN_SEMICOLON) {
        CompileError(afterLiteral.line, "Expected ;");
      }
      
      Instruction inputInstr = {0};
      
      inputInstr.opcode = OP_INPUT_STR;
      inputInstr.line = token.line;
      inputInstr.hasPrompt = 1;
      inputInstr.srcVarIndex = -1;
      inputInstr.stringLiteral = afterInput.value;
      
      EmitInstruction(inputInstr);
      
      Instruction discard = {0};
      
      discard.opcode = OP_POP_STRING_VALUE;
      discard.line = token.line;
      
      EmitInstruction(discard);
      
      return LexerNext();
    }
    
    // Used as a bare statement (e.g. a "press enter to continue" prompt, or
    // a prompt built from a variable/format()/nested input): reuses the
    // exact same parsing as input-as-an-expression, just discards whatever
    // line was read afterward, the same way an unused function call's
    // return value is discarded.
    StringResult value = ParseInputExpr(token, afterInput);
    
    if(value.next.type != TOKEN_SEMICOLON) {
      CompileError(value.next.line, "Expected ;");
    }
    
    Instruction discard = {0};
    
    discard.opcode = OP_POP_STRING_VALUE;
    discard.line = token.line;
    
    EmitInstruction(discard);
    
    return LexerNext();
  }
  
  if(token.type == TOKEN_KW_MODULE) {
    return ParseModuleStatement(token);
  }
  
  if(token.type == TOKEN_KW_LIBRARY) {
    return ParseLibraryStatement(token);
  }
  
  if(token.type == TOKEN_KW_IF) {
    return ParseIfStatement(token.column);
  }
  
  if(token.type == TOKEN_KW_WHILE) {
    return ParseWhileStatement(token);
  }
  
  if(token.type == TOKEN_KW_FOR) {
    return ParseForStatement(token);
  }
  
  if(token.type == TOKEN_KW_FUNCTION) {
    if(insideFunctionBody) {
      CompileError(token.line, "Functions cannot be nested");
    }
    
    return ParseFunctionDefinition(token);
  }
  
  if(token.type == TOKEN_KW_RETURN) {
    return ParseReturnStatement(token);
  }
  
  CompileError(token.line, "Expected statement");
}

// Convert source into bytecode
static void OptimizeBytecode(void) {
  int n = bytecodeCount;
  char* removed = calloc((size_t)n, 1);
  if(removed == NULL) ParserOutOfMemory();

  /* Fuse scalar compound assignment:
     PUSH_VAR x; PUSH_NUMBER c; ADD/SUB; STORE_VAR x  -> ADD/SUB_CONST_SCALAR x,c */
  for(int i = 0; i + 3 < n; i++) {
    Instruction* a = &bytecode[i];
    Instruction* b = &bytecode[i+1];
    Instruction* c = &bytecode[i+2];
    Instruction* d = &bytecode[i+3];
    if(a->opcode == OP_PUSH_VAR &&
       b->opcode == OP_PUSH_NUMBER &&
       (c->opcode == OP_ADD || c->opcode == OP_SUB) &&
       d->opcode == OP_STORE_VAR &&
       a->varIndex == d->varIndex && a->isLocal == d->isLocal) {
      Instruction fused = *d;
      fused.opcode = (c->opcode == OP_ADD) ? OP_ADD_CONST_SCALAR : OP_SUB_CONST_SCALAR;
      fused.numberValue = b->numberValue;
      fused.line = d->line;
      bytecode[i] = fused;
      removed[i+1] = removed[i+2] = removed[i+3] = 1;
      i += 3;
    }
  }

  /* Fuse scalar var-vs-const comparison followed by conditional jump:
     PUSH_VAR x; PUSH_NUMBER c; CMP_xx; JUMP_IF_FALSE t -> JMP_IF_VAR_xx_CONST */
  for(int i = 0; i + 3 < n; i++) {
    if(removed[i]) continue;
    Instruction* a = &bytecode[i];
    Instruction* b = &bytecode[i+1];
    Instruction* c = &bytecode[i+2];
    Instruction* d = &bytecode[i+3];
    if(a->opcode == OP_PUSH_VAR &&
       b->opcode == OP_PUSH_NUMBER &&
       d->opcode == OP_JUMP_IF_FALSE) {
      Opcode fused = (Opcode)0;
      if(c->opcode == OP_CMP_LT) fused = OP_JMP_IF_VAR_LT_CONST;
      else if(c->opcode == OP_CMP_LE) fused = OP_JMP_IF_VAR_LE_CONST;
      else if(c->opcode == OP_CMP_GT) fused = OP_JMP_IF_VAR_GT_CONST;
      else if(c->opcode == OP_CMP_GE) fused = OP_JMP_IF_VAR_GE_CONST;
      else if(c->opcode == OP_CMP_EQ) fused = OP_JMP_IF_VAR_EQ_CONST;
      else if(c->opcode == OP_CMP_NE) fused = OP_JMP_IF_VAR_NE_CONST;
      if(fused != (Opcode)0) {
        Instruction j = *d;
        j.opcode = fused;
        j.varIndex = a->varIndex;
        j.isLocal = a->isLocal;
        j.numberValue = b->numberValue;
        j.line = d->line;
        bytecode[i] = j;
        removed[i+1] = removed[i+2] = removed[i+3] = 1;
        i += 3;
      }
    }
  }

  int* newIndex = malloc((size_t)(n + 1) * sizeof(int));
  if(newIndex == NULL) ParserOutOfMemory();
  int write = 0;
  for(int i = 0; i < n; i++) {
    newIndex[i] = write;
    if(!removed[i]) {
      if(write != i) bytecode[write] = bytecode[i];
      write++;
    }
  }
  newIndex[n] = write;

  for(int i = 0; i < write; i++) {
    Opcode op = bytecode[i].opcode;
    if(op == OP_JUMP || op == OP_JUMP_IF_FALSE ||
       op == OP_JMP_IF_VAR_LT_CONST || op == OP_JMP_IF_VAR_LE_CONST ||
       op == OP_JMP_IF_VAR_GT_CONST || op == OP_JMP_IF_VAR_GE_CONST ||
       op == OP_JMP_IF_VAR_EQ_CONST || op == OP_JMP_IF_VAR_NE_CONST) {
      int target = bytecode[i].jumpTarget;
      if(target >= 0 && target <= n) bytecode[i].jumpTarget = newIndex[target];
    }
  }

  bytecodeCount = write;
  free(newIndex);
  free(removed);
}

void Compile() {
  bytecodeCap = INITIAL_BYTECODE_CAP;
  bytecode = malloc((size_t) bytecodeCap * sizeof(Instruction));
  if(bytecode == NULL) {
    ParserOutOfMemory();
  }
  
  Token token = LexerNext();
  
  while(token.type != TOKEN_EOF) {
    token = ParseStatement(token);
  }
  
  // Add program stop
  Instruction halt = {0};
  
  halt.opcode = OP_HALT;
  
  EmitInstruction(halt);

  OptimizeBytecode();
  
  // Compilation is done, so the peak variable count is now final -- the VM
  // uses this to size its own storage, instead of a fixed cap.
  variableSlotCount = peakSymbolCount;
}
