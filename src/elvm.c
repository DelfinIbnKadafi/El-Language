#ifndef _WIN32
#define _POSIX_C_SOURCE 199309L
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <ctype.h>
#include <limits.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "elvm.h"
#include "source.h"
#include "plugin.h"
#include "dict.h"

// Sized generously since recursive functions can leave several pending
// values on this stack per nesting level (e.g. 'return 1 + f(n - 1);' keeps
// its '1' here while the recursive call runs), not just one per call depth.
#define MAX_STACK 8192

// Peak number of variables simultaneously in scope anywhere in the compiled
// program, set by main.c right before VMRun() -- see elvm.h.
int variableSlotCount = 0;

// Name of the main source file, used for errors that have no line
char* currentFilename;

// NONE status of the value most recently pushed by OP_PUSH_VAR / OP_PUSH_ARR,
// used to implement "== NONE" checks and bare "x = y;" NONE propagation
int lastPushedIsNone;

// Stop with a clear out-of-memory error and check realloc results safely.
void FailOutOfMemory(int line);
void* CheckRealloc(void* ptr, size_t size, int line);

// Write an int value as text without the UB of casting a double outside the
// 32-bit int range to int (integer arithmetic can produce such values).
void FormatIntValue(double value, char* out, size_t outSize) {
  if(value >= -2147483648.0 && value <= 2147483647.0) {
    snprintf(out, outSize, "%d", (int) value);
  } else {
    snprintf(out, outSize, "%.0f", value);
  }
}

// Push a value onto the numeric evaluation stack (see 'double stack[]' below).
static inline void Push(double value);

Variable* variables;
int variableCount = 0;

// Function-local variable slots. Unlike globals (above), a local slot's
// storage is not one fixed Variable -- it's swapped in/out per call (see
// CallFrame below) so that recursive calls each get their own independent
// copy of a function's parameters and local variables. NULL until a call
// currently has that slot allocated.
Variable** localSlots;

// One entry per currently-active function call (a real call stack), enabling
// correct recursion: each call gets its own storage for whichever local slots
// it declares (parameters + body locals), and the slot each one occupied
// before this call (NULL, or the paused outer call's own instance if this is
// a recursive re-entry) is restored once this call returns.
typedef struct {
  int returnAddress;
  
  int* savedSlots;
  Variable** savedPointers;
  int savedCount;
  
  // Whether a given local slot has already been bound during this specific
  // call, so a declare instruction that re-runs (e.g. a var inside a loop
  // inside the function) reuses its own storage instead of re-registering.
  int* slotRegistered;
} CallFrame;

CallFrame callStack[MAX_CALL_DEPTH];
int callStackTop = 0;

// Allocate every variable-slot-sized array now that variableSlotCount is
// known (right after compilation, before the program actually runs).
void InitVariableStorage() {
  // At least 1 so a program with zero declared variables still gets valid,
  // zero-length-safe allocations instead of malloc(0).
  int count = variableSlotCount > 0 ? variableSlotCount : 1;
  
  variables = calloc(count, sizeof(Variable));
  localSlots = calloc(count, sizeof(Variable*));
  
  if(variables == NULL || localSlots == NULL) {
    FailOutOfMemory(-1);
  }
  
  for(int i = 0; i < MAX_CALL_DEPTH; i++) {
    callStack[i].savedSlots = calloc(count, sizeof(int));
    callStack[i].savedPointers = calloc(count, sizeof(Variable*));
    callStack[i].slotRegistered = calloc(count, sizeof(int));
    
    if(callStack[i].savedSlots == NULL || callStack[i].savedPointers == NULL ||
       callStack[i].slotRegistered == NULL) {
      FailOutOfMemory(-1);
    }
  }
}

// String-value stack, used to pass string arguments into a function call and
// to receive a function's string return value. A real stack (not a flat
// array indexed by position) so nested calls -- e.g. a function call used as
// the argument to another call -- nest correctly, the same way the numeric
// eval stack already does for arithmetic. Each slot is heap-allocated and
// sized to whatever text it actually holds, so a string value passing
// through here has no fixed length limit.
#define MAX_STRING_STACK 1024

char* stringValueStack[MAX_STRING_STACK];
int stringValueStackIsNone[MAX_STRING_STACK];
int stringValueStackTop = 0;

// Stop with a clear out-of-memory error, reporting the source line when one
// is available (line < 0 omits the location, e.g. during startup).
void FailOutOfMemory(int line) {
  if(line >= 0) {
    printf("%s (%d) : Out of memory\n", LocationFile(line), LocationLine(line));
  } else {
    printf("Out of memory\n");
  }
  
  fflush(stdout);
  exit(1);
}

// Check a reallocation result without overwriting the caller's old pointer.
void* CheckRealloc(void* ptr, size_t size, int line) {
  void* result = realloc(ptr, size);
  
  if(result == NULL) {
    FailOutOfMemory(line);
  }
  
  return result;
}

// Push a copy of 'text' onto the string-value stack, replacing whatever
// (if anything) previously occupied that slot. Bounds checking lives here so
// every caller -- including built-ins and dictionary reads -- is protected.
void PushStringValue(const char* text, int line) {
  if(stringValueStackTop >= MAX_STRING_STACK) {
    printf("%s (%d) : Stack overflow: too many nested string arguments/returns\n", LocationFile(line), LocationLine(line));
    exit(1);
  }
  
  char* copy = malloc(strlen(text) + 1);
  
  if(copy == NULL) {
    FailOutOfMemory(line);
  }
  
  free(stringValueStack[stringValueStackTop]);
  strcpy(copy, text);
  stringValueStack[stringValueStackTop] = copy;
  stringValueStackTop++;
}

// One argument collected for a format() call (or the print/input sugar that
// builds on the same mechanism). Values are read straight off the numeric or
// string eval stack, in argument order, by OP_FORMAT_ARG -- see below.
typedef struct {
  VarType type;
  double numberValue;    // meaningful for INT/FLOAT/BOOL
  int isNone;
  char* stringValue;     // meaningful for STR, heap-allocated
  struct Dict* dict;     // meaningful for DICT; borrowed unless dictOwned is set
  int dictOwned;         // 1 when this arg owns 'dict' (e.g. native dict arg copy)
} FormatArg;

// One in-progress format() call's argument list. A real stack (not a single
// list) so a format() call nested inside another format() call's arguments
// builds its own list without disturbing the outer one, the same reasoning
// as stringValueStack/returnedArrStack above.
typedef struct {
  FormatArg* args;
  int count;
  int capacity;
} FormatArgList;

#define MAX_FORMAT_NESTING 64

FormatArgList formatArgListStack[MAX_FORMAT_NESTING];
int formatArgListTop = 0;

// Start collecting arguments for a new format() call.
void BeginFormatArgs() {
  FormatArgList* list = &formatArgListStack[formatArgListTop++];
  
  list->count = 0;
  list->capacity = 0;
  list->args = NULL;
}

// Parse 'text' as a number only if the ENTIRE text is a valid number (not
// just a leading prefix of it) -- used by int()/float() so "12abc" is
// rejected instead of silently becoming 12.
int ParseFullNumber(const char* text, double* out) {
  char* end = NULL;
  double value = strtod(text, &end);
  
  if(end == text || *end != '\0') {
    return 0;
  }
  
  *out = value;
  return 1;
}

// Run a built-in function given its already-collected, type-tagged argument
// list, and leave the result on whichever stack matches its type (the
// numeric stack for int/float/bool, or the string stack for str) -- exactly
// like a user function's return value would be.
void RunBuiltin(int builtinId, FormatArgList* args, int line) {
  switch(builtinId) {
    case BUILTIN_INT:
    case BUILTIN_FLOAT: {
      FormatArg a = args->args[0];
      int isNone = a.isNone;
      double value = 0;
      
      if(!isNone) {
        if(a.type == VAR_STR) {
          if(!ParseFullNumber(a.stringValue, &value)) {
            isNone = 1;
          }
        } else {
          value = a.numberValue;
        }
        
        if(builtinId == BUILTIN_INT) {
          double truncated = trunc(value);
          
          // A value that isn't a finite, whole int is NONE rather than an
          // undefined double->integer conversion.
          if(!isfinite(truncated) || truncated < -2147483648.0 || truncated > 2147483647.0) {
            isNone = 1;
          } else {
            value = truncated;
          }
        }
      }
      
      Push(isNone ? 0 : value);
      lastPushedIsNone = isNone;
      break;
    }
    case BUILTIN_STR: {
      FormatArg a = args->args[0];
      char piece[64];
      
      if(a.isNone) {
        strcpy(piece, "NONE");
      } else if(a.type == VAR_STR) {
        PushStringValue(a.stringValue, line);
        stringValueStackIsNone[stringValueStackTop - 1] = 0;
        break;
      } else if(a.type == VAR_BOOL) {
        strcpy(piece, a.numberValue != 0 ? "true" : "false");
      } else if(a.type == VAR_INT) {
        FormatIntValue(a.numberValue, piece, sizeof(piece));
      } else {
        sprintf(piece, "%g", a.numberValue);
      }
      
      PushStringValue(piece, line);
      stringValueStackIsNone[stringValueStackTop - 1] = 0;
      break;
    }
    case BUILTIN_LEN: {
      FormatArg a = args->args[0];
      
      if(a.isNone) {
        Push(0);
        lastPushedIsNone = 1;
      } else {
        Push((double) strlen(a.stringValue));
        lastPushedIsNone = 0;
      }
      break;
    }
    case BUILTIN_DICT_LEN: {
      Push((double) args->args[0].dict->count);
      lastPushedIsNone = 0;
      break;
    }
    case BUILTIN_HAS_KEY: {
      FormatArg key = args->args[1];
      
      Push(!key.isNone && DictFind(args->args[0].dict, key.stringValue) != NULL ? 1 : 0);
      lastPushedIsNone = 0;
      break;
    }
    case BUILTIN_REMOVE_KEY: {
      FormatArg key = args->args[1];
      
      Push(!key.isNone && DictRemove(args->args[0].dict, key.stringValue) ? 1 : 0);
      lastPushedIsNone = 0;
      break;
    }
    case BUILTIN_KEY_AT: {
      Dict* dict = args->args[0].dict;
      FormatArg position = args->args[1];
      double pos = position.numberValue;
      
      if(position.isNone || pos != floor(pos) || pos < 0 || pos >= dict->count) {
        printf("%s (%d) : Key position %g is out of range (the dictionary has %d key(s))\n", LocationFile(line), LocationLine(line), pos, dict->count);
        exit(1);
      }
      
      PushStringValue(dict->entries[(int) pos].key, line);
      stringValueStackIsNone[stringValueStackTop - 1] = 0;
      break;
    }
    case BUILTIN_ABS: {
      FormatArg a = args->args[0];
      
      Push(a.isNone ? 0 : fabs(a.numberValue));
      lastPushedIsNone = 0;
      break;
    }
    case BUILTIN_MIN:
    case BUILTIN_MAX: {
      // NONE behaves like 0 here, the same as everywhere else numbers are
      // combined (e.g. "NONE + 1" is 1) -- min()/max() aren't exceptions.
      double a = args->args[0].isNone ? 0 : args->args[0].numberValue;
      double b = args->args[1].isNone ? 0 : args->args[1].numberValue;
      
      Push(builtinId == BUILTIN_MIN ? fmin(a, b) : fmax(a, b));
      lastPushedIsNone = 0;
      break;
    }
    case BUILTIN_POW: {
      double base = args->args[0].isNone ? 0 : args->args[0].numberValue;
      double exp = args->args[1].isNone ? 0 : args->args[1].numberValue;
      
      Push(pow(base, exp));
      lastPushedIsNone = 0;
      break;
    }
    case BUILTIN_SQRT: {
      double value = args->args[0].isNone ? 0 : args->args[0].numberValue;
      
      if(value < 0) {
        printf("%s (%d) : sqrt() of a negative number\n", LocationFile(line), LocationLine(line));
        exit(1);
      }
      
      Push(sqrt(value));
      lastPushedIsNone = 0;
      break;
    }
    case BUILTIN_ROUND:
    case BUILTIN_FLOOR:
    case BUILTIN_CEIL: {
      FormatArg a = args->args[0];
      double result = 0;
      
      if(!a.isNone) {
        result = builtinId == BUILTIN_ROUND ? round(a.numberValue) :
          builtinId == BUILTIN_FLOOR ? floor(a.numberValue) : ceil(a.numberValue);
      }
      
      Push(result);
      lastPushedIsNone = a.isNone;
      break;
    }
    case BUILTIN_UPPER:
    case BUILTIN_LOWER: {
      FormatArg a = args->args[0];
      
      if(a.isNone) {
        PushStringValue("", line);
        stringValueStackIsNone[stringValueStackTop - 1] = 1;
      } else {
        char* text = DupString(a.stringValue);
        
        if(text == NULL) {
          FailOutOfMemory(line);
        }
        
        for(int i = 0; text[i] != '\0'; i++) {
          text[i] = builtinId == BUILTIN_UPPER ? toupper((unsigned char) text[i]) : tolower((unsigned char) text[i]);
        }
        
        PushStringValue(text, line);
        stringValueStackIsNone[stringValueStackTop - 1] = 0;
        free(text);
      }
      
      break;
    }
    case BUILTIN_TRIM: {
      FormatArg a = args->args[0];
      
      if(a.isNone) {
        PushStringValue("", line);
        stringValueStackIsNone[stringValueStackTop - 1] = 1;
      } else {
        int start = 0;
        int end = (int) strlen(a.stringValue);
        
        while(isspace((unsigned char) a.stringValue[start])) {
          start++;
        }
        
        while(end > start && isspace((unsigned char) a.stringValue[end - 1])) {
          end--;
        }
        
        char* text = malloc(end - start + 1);
        
        if(text == NULL) {
          FailOutOfMemory(line);
        }
        
        memcpy(text, a.stringValue + start, end - start);
        text[end - start] = '\0';
        
        PushStringValue(text, line);
        stringValueStackIsNone[stringValueStackTop - 1] = 0;
        free(text);
      }
      
      break;
    }
    case BUILTIN_RANDOM: {
      double minVal = args->args[0].isNone ? 0 : args->args[0].numberValue;
      double maxVal = args->args[1].isNone ? 0 : args->args[1].numberValue;
      
      if(minVal > maxVal) {
        printf("%s (%d) : random(): min is greater than max\n", LocationFile(line), LocationLine(line));
        exit(1);
      }
      
      // Stay in the double domain: int bounds fit exactly in a double, while
      // converting to long long would overflow for values outside its range.
      double span = maxVal - minVal + 1;
      double result = floor(minVal + ((double) rand() / ((double) RAND_MAX + 1)) * span);
      
      Push(result);
      lastPushedIsNone = 0;
      break;
    }
    case BUILTIN_SLEEP: {
      double ms = args->args[0].isNone ? 0 : args->args[0].numberValue;
      
      if(ms < 0) {
        ms = 0;
      }
      
#ifdef _WIN32
      Sleep((DWORD) ms);
#else
      {
        struct timespec ts;
        
        ts.tv_sec = (time_t) (ms / 1000);
        ts.tv_nsec = (long) (((long) ms % 1000) * 1000000);
        nanosleep(&ts, NULL);
      }
#endif
      
      Push(0);
      lastPushedIsNone = 0;
      break;
    }
  }
}

// Append one already-evaluated argument to the current (innermost) format()
// call's argument list, growing it as needed -- no fixed cap on argument count.
void PushFormatArg(VarType type, double numberValue, int isNone, const char* stringValue) {
  FormatArgList* list = &formatArgListStack[formatArgListTop - 1];
  
  if(list->count >= list->capacity) {
    if(list->capacity > INT_MAX / 2 / (int) sizeof(FormatArg)) {
      FailOutOfMemory(-1);
    }
    
    list->capacity = list->capacity == 0 ? 8 : list->capacity * 2;
    list->args = CheckRealloc(list->args, (size_t) list->capacity * sizeof(FormatArg), -1);
  }
  
  FormatArg* slot = &list->args[list->count++];
  
  slot->type = type;
  slot->numberValue = numberValue;
  slot->isNone = isNone;
  slot->stringValue = stringValue != NULL ? DupString(stringValue) : NULL;
  
  if(stringValue != NULL && slot->stringValue == NULL) {
    FailOutOfMemory(-1);
  }
  slot->dict = NULL;
  slot->dictOwned = 0;
}

// Free an argument list's own storage (not the list struct itself, which
// lives inline in formatArgListStack).
void FreeFormatArgList(FormatArgList* list) {
  for(int i = 0; i < list->count; i++) {
    free(list->args[i].stringValue);
    if(list->args[i].dictOwned) {
      DictFree(list->args[i].dict);
    }
  }
  
  free(list->args);
}

// Format one value according to a single %s/%d/%f/%b specifier, appending
// the result to a dynamically growing output buffer.
void AppendFormattedArg(char** out, int* outCap, int* outLen, char specifier, FormatArg arg, int line) {
  char piece[64];
  
  // A dictionary entry that holds NONE: it was collected before the specifier
  // was known, so it takes whatever type the specifier asks for
  if(arg.type == VAR_NONE) {
    arg.isNone = 1;
    arg.type = specifier == 's' ? VAR_STR : specifier == 'b' ? VAR_BOOL : VAR_INT;
  }
  
  if(specifier == 's') {
    if(arg.type != VAR_STR) {
      printf("%s (%d) : Format specifier %%s expects a string argument\n", LocationFile(line), LocationLine(line));
      exit(1);
    }
    
    const char* text = arg.isNone ? "NONE" : arg.stringValue;
    
    int addLen = (int) strlen(text);
    
    while(*out == NULL || *outLen + addLen + 1 >= *outCap) {
      if(*outCap > INT_MAX / 2) {
        FailOutOfMemory(line);
      }
      
      *outCap = *outCap == 0 ? 64 : *outCap * 2;
      *out = CheckRealloc(*out, (size_t) *outCap, line);
    }
    
    strcpy(*out + *outLen, text);
    *outLen += addLen;
    return;
  }
  
  if(specifier == 'b') {
    if(arg.type != VAR_BOOL) {
      printf("%s (%d) : Format specifier %%b expects a boolean argument\n", LocationFile(line), LocationLine(line));
      exit(1);
    }
    
    strcpy(piece, arg.isNone ? "NONE" : (arg.numberValue != 0 ? "true" : "false"));
  } else if(specifier == 'd') {
    if(arg.type != VAR_INT && arg.type != VAR_FLOAT) {
      printf("%s (%d) : Format specifier %%d expects an int or float argument\n", LocationFile(line), LocationLine(line));
      exit(1);
    }
    
    if(arg.isNone) {
      strcpy(piece, "NONE");
    } else {
      FormatIntValue(arg.numberValue, piece, sizeof(piece));
    }
  } else if(specifier == 'f') {
    if(arg.type != VAR_INT && arg.type != VAR_FLOAT) {
      printf("%s (%d) : Format specifier %%f expects an int or float argument\n", LocationFile(line), LocationLine(line));
      exit(1);
    }
    
    if(arg.isNone) {
      strcpy(piece, "NONE");
    } else {
      sprintf(piece, "%g", arg.numberValue);
    }
  } else {
    printf("%s (%d) : Unknown format specifier %%%c\n", LocationFile(line), LocationLine(line), specifier);
    exit(1);
  }
  
  int addLen = (int) strlen(piece);
  
  while(*out == NULL || *outLen + addLen + 1 >= *outCap) {
    if(*outCap > INT_MAX / 2) {
      FailOutOfMemory(line);
    }
    
    *outCap = *outCap == 0 ? 64 : *outCap * 2;
    *out = CheckRealloc(*out, (size_t) *outCap, line);
  }
  
  strcpy(*out + *outLen, piece);
  *outLen += addLen;
}

// Walk a format string left to right, copying literal text through as-is and
// substituting each %s/%d/%f/%b with the next argument from 'list', in
// order. "%%" is an escape for a literal '%'. Returns a freshly heap
// allocated, unbounded result -- caller owns it and must free it.
char* BuildFormattedString(const char* fmt, FormatArgList* list, int line) {
  char* out = NULL;
  int outCap = 0;
  int outLen = 0;
  int argIndex = 0;
  
  for(int i = 0; fmt[i] != '\0'; i++) {
    if(fmt[i] == '%' && fmt[i + 1] == '%') {
      char percent[2] = "%";
      
      while(out == NULL || outLen + 2 >= outCap) {
        if(outCap > INT_MAX / 2) {
          FailOutOfMemory(line);
        }
        
        outCap = outCap == 0 ? 64 : outCap * 2;
        out = CheckRealloc(out, (size_t) outCap, line);
      }
      
      strcpy(out + outLen, percent);
      outLen += 1;
      i++;
      continue;
    }
    
    if(fmt[i] == '%' && (fmt[i + 1] == 's' || fmt[i + 1] == 'd' || fmt[i + 1] == 'f' || fmt[i + 1] == 'b')) {
      if(argIndex >= list->count) {
        printf("%s (%d) : Format string expects more arguments than were given\n", LocationFile(line), LocationLine(line));
        exit(1);
      }
      
      AppendFormattedArg(&out, &outCap, &outLen, fmt[i + 1], list->args[argIndex], line);
      argIndex++;
      i++;
      continue;
    }
    
    char single[2] = {fmt[i], '\0'};
    
    while(out == NULL || outLen + 2 >= outCap) {
      if(outCap > INT_MAX / 2) {
        FailOutOfMemory(line);
      }
      
      outCap = outCap == 0 ? 64 : outCap * 2;
      out = CheckRealloc(out, (size_t) outCap, line);
    }
    
    strcpy(out + outLen, single);
    outLen += 1;
  }
  
  if(argIndex < list->count) {
    printf("%s (%d) : Format string was given more arguments than it uses\n", LocationFile(line), LocationLine(line));
    exit(1);
  }
  
  if(out == NULL) {
    out = DupString("");
  }
  
  return out;
}

// Holds an array a function just returned, until whatever the caller does
// with it (assign into a real variable, index once, or ignore it) consumes
// it. A real stack, not a single slot, so a returned array used as part of
// preparing another call (or another array return) nests correctly, the same
// reasoning as stringValueStack above. Each entry owns its own storage and
// is always freed by whichever opcode consumes it.
#define MAX_RETURNED_ARR_STACK 64

Variable* returnedArrStack[MAX_RETURNED_ARR_STACK];
int returnedArrStackTop = 0;

// Evaluation stack, used for numeric expression math (int, float, bool, comparisons, indices)
double stack[MAX_STACK];
int stackTop = 0;

// Push value onto evaluation stack
static inline void Push(double value) {
  if(stackTop >= MAX_STACK) {
    printf("%s : Stack overflow: expression nesting or recursion too deep\n", currentFilename);
    exit(1);
  }
  
  stack[stackTop++] = value;
}

// Pop value from evaluation stack
static inline double Pop() {
  return stack[--stackTop];
}

// Validate an array index is within bounds, stopping the program with a clear
// error if not. Returns the index as an int for convenience.
static inline int CheckBounds(double rawIndex, int size, int line) {
  // Check before converting to int: casting a huge (or NaN) double to int is
  // undefined behavior and can wrap into a seemingly valid index.
  if(!(rawIndex >= 0 && rawIndex < size)) {
    printf("%s (%d) : Array index %g out of bounds (size %d)\n", LocationFile(line), LocationLine(line), rawIndex, size);
    exit(1);
  }
  
  return (int) rawIndex;
}

// Allocate the number/isNone storage for a variable holding 'size' elements,
// stopping the program with a clear error if memory could not be obtained.
// Above this, Linux's memory overcommit can let malloc "succeed" and then
// have the OS kill the process later once the memory is actually touched,
// which looks like a crash rather than a clean error. Refuse before that
// point instead, with a clear message.
#define MAX_SAFE_ALLOCATION_BYTES 1073741824L

// Check that a requested allocation of 'count' elements of 'elementSize' bytes
// each stays within a sane total, stopping the program with a clear error if not.
void CheckAllocationSize(long long count, long long elementSize, int line) {
  // 'count' and 'elementSize' can both be near INT_MAX, so multiply in 64-bit
  // integer arithmetic (the double version could silently round near the cap).
  long long totalBytes = count * elementSize;
  
  if(totalBytes > MAX_SAFE_ALLOCATION_BYTES) {
    printf("%s (%d) : Requested storage (%.0f MB) exceeds the safety limit of %ld MB\n",
      LocationFile(line), LocationLine(line), (double) totalBytes / (1024 * 1024), MAX_SAFE_ALLOCATION_BYTES / (1024 * 1024));
    exit(1);
  }
}

// Resolve a variable reference to its physical storage: the global table for
// a global variable, or the currently-active call's own slot for a local one.
static inline Variable* ResolveVariable(int varIndex, int isLocal) {
  if(isLocal) {
    return localSlots[varIndex];
  }
  
  return &variables[varIndex];
}

// Frees whatever storage this variable slot currently holds (if any) and
// resets it to a clean, unallocated state. MUST be called before an
// OP_DECLARE_* instruction overwrites the slot's type/arraySize/etc, since it
// relies on those fields still holding the slot's PREVIOUS declaration to
// free correctly. This matters once block scoping is involved: sibling
// blocks can let two unrelated variables (different name, possibly different
// type or array size) share the same physical slot, and loop bodies can
// re-run the same declare instruction on every iteration.
void FreeVariableStorage(Variable* v) {
  free(v->numbers);
  v->numbers = NULL;
  
  if(v->strings != NULL) {
    for(int i = 0; i < v->arraySize; i++) {
      free(v->strings[i]);
    }
    
    free(v->strings);
    v->strings = NULL;
  }
  
  free(v->isNone);
  v->isNone = NULL;
  
  if(v->dicts != NULL) {
    for(int i = 0; i < v->arraySize; i++) {
      DictFree(v->dicts[i]);
    }
    
    free(v->dicts);
    v->dicts = NULL;
  }
}

void AllocateNumberStorage(Variable* v, int size, int line) {
  CheckAllocationSize(size, (long long) sizeof(double) + (long long) sizeof(int), line);
  
  v->numbers = calloc((size_t) size, sizeof(double));
  v->isNone = malloc((size_t) size * sizeof(int));
  
  if(v->numbers == NULL || v->isNone == NULL) {
    printf("%s (%d) : Failed to allocate array of size %d\n", LocationFile(line), LocationLine(line), size);
    exit(1);
  }
}

// Allocate the string storage for a variable holding 'size' elements, each up
// to 'strSize' characters, stopping the program with a clear error if memory
// could not be obtained.
void AllocateStringStorage(Variable* v, int size, int strSize, int line) {
  CheckAllocationSize(size, (long long) strSize + 1 + (long long) sizeof(char*) + (long long) sizeof(int), line);
  
  v->strings = malloc((size_t) size * sizeof(char*));
  v->isNone = malloc((size_t) size * sizeof(int));
  
  if(v->strings == NULL || v->isNone == NULL) {
    printf("%s (%d) : Failed to allocate array of size %d\n", LocationFile(line), LocationLine(line), size);
    exit(1);
  }
  
  for(int i = 0; i < size; i++) {
    v->strings[i] = calloc((size_t) strSize + 1, sizeof(char));
    
    if(v->strings[i] == NULL) {
      printf("%s (%d) : Failed to allocate string storage\n", LocationFile(line), LocationLine(line));
      exit(1);
    }
  }
}

// Free the dynamically allocated storage of every declared variable, called
// once the program finishes running. Iterates over the variableSlotCount
// bound (not variableCount, which can be inflated by a var declaration that
// sits inside a loop body and therefore runs more than once) and skips any
// slot that was never actually allocated.
void FreeAllVariables() {
  for(int i = 0; i < variableSlotCount; i++) {
    if(variables[i].numbers == NULL && variables[i].strings == NULL && variables[i].dicts == NULL) {
      continue;
    }
    
    if(variables[i].dicts != NULL) {
      for(int j = 0; j < variables[i].arraySize; j++) {
        DictFree(variables[i].dicts[j]);
      }
      
      free(variables[i].dicts);
    }
    
    free(variables[i].numbers);
    
    if(variables[i].strings != NULL) {
      for(int j = 0; j < variables[i].arraySize; j++) {
        free(variables[i].strings[j]);
      }
      
      free(variables[i].strings);
    }
    
    free(variables[i].isNone);
  }
}

// Resolve the string to copy for OP_DECLARE_STR / OP_STORE_STR / OP_BROADCAST_STR_ARR
// into 'out', and write whether it's NONE into 'outIsNone'. Handles three source
// kinds: a value popped from the string-value stack (used to bind a string
// parameter, or to receive a function call's string return value), a literal,
// or an existing variable (whole, or one array element -- index popped from
// the stack when srcIsArray is set). Must be called before popping any
// destination index: a variable source's array index, if any, was pushed
// after it and therefore sits on top of the stack.
//
// Returns a freshly heap-allocated, unbounded copy of the source text --
// the caller owns it and must free it. A destination with a smaller strSize
// (e.g. storing into a str[5] variable) truncates its own copy afterward;
// the value resolved here is never truncated up front.
char* ResolveStoreSource(Instruction instruction, int* outIsNone) {
  if(instruction.sourceFromArgStack) {
    stringValueStackTop--;
    
    *outIsNone = stringValueStackIsNone[stringValueStackTop];
    return DupString(stringValueStack[stringValueStackTop]);
  }
  
  if(instruction.sourceFromReturnedArrIndex) {
    returnedArrStackTop--;
    Variable* src = returnedArrStack[returnedArrStackTop];
    
    int idx = CheckBounds(Pop(), src->arraySize, instruction.line);
    
    *outIsNone = src->isNone[idx];
    char* result = DupString(src->strings[idx]);
    
    FreeVariableStorage(src);
    free(src);
    return result;
  }
  
  if(instruction.srcVarIndex == -1) {
    *outIsNone = 0;
    return DupString(instruction.stringLiteral);
  }
  
  Variable* srcV = ResolveVariable(instruction.srcVarIndex, instruction.srcIsLocal);
  int srcIdx = 0;
  
  if(instruction.srcIsArray) {
    srcIdx = CheckBounds(Pop(), srcV->arraySize, instruction.line);
  }
  
  *outIsNone = srcV->isNone[srcIdx];
  return DupString(srcV->strings[srcIdx]);
}


// Enter a new function call: remember where to resume once it returns.
// Local-slot storage is bound lazily as each parameter/var declare
// instruction actually executes (see OP_DECLARE_* below), not here.
void PushCallFrame(int returnAddress, int line) {
  if(callStackTop >= MAX_CALL_DEPTH) {
    printf("%s (%d) : Stack overflow: too many nested/recursive function calls\n", LocationFile(line), LocationLine(line));
    exit(1);
  }
  
  CallFrame* frame = &callStack[callStackTop++];
  
  frame->returnAddress = returnAddress;
  frame->savedCount = 0;
  
  for(int i = 0; i < variableSlotCount; i++) {
    frame->slotRegistered[i] = 0;
  }
}

// Leave the current function call: free every local slot this specific call
// bound, and restore whatever occupied that slot before this call (NULL, or
// the paused outer call's own instance if this was a recursive re-entry).
// Returns the address execution should resume at.
int PopCallFrame() {
  CallFrame* frame = &callStack[--callStackTop];
  
  for(int i = 0; i < frame->savedCount; i++) {
    int slot = frame->savedSlots[i];
    
    FreeVariableStorage(localSlots[slot]);
    free(localSlots[slot]);
    
    localSlots[slot] = frame->savedPointers[i];
  }
  
  return frame->returnAddress;
}

// Bind a local slot for use during the currently-active call: the first time
// this slot is touched during this specific call, stash whatever occupied it
// before (for restoration on return) and start it fresh; a later re-run of
// the same declare instruction (e.g. a var inside a loop inside the
// function) reuses the storage already bound earlier in this same call.
// Returns the slot's live storage, ready to be (re)populated by the caller.
Variable* BindLocalSlot(int varIndex) {
  CallFrame* frame = &callStack[callStackTop - 1];
  
  if(!frame->slotRegistered[varIndex]) {
    frame->savedSlots[frame->savedCount] = varIndex;
    frame->savedPointers[frame->savedCount] = localSlots[varIndex];
    frame->savedCount++;
    frame->slotRegistered[varIndex] = 1;
    
    localSlots[varIndex] = calloc(1, sizeof(Variable));
    
    if(localSlots[varIndex] == NULL) {
      FailOutOfMemory(-1);
    }
  }
  
  return localSlots[varIndex];
}

// Split 'text' into whitespace-delimited tokens. Each token is a freshly
// heap-allocated, unbounded string; the array itself is also heap-allocated.
// Caller owns both and must free them (see FreeTokens).
char** TokenizeWhitespace(const char* text, int* outCount) {
  int tokenCount = 0;
  int tokenCapacity = 8;
  char** tokens = malloc(tokenCapacity * sizeof(char*));
  
  if(tokens == NULL) {
    FailOutOfMemory(-1);
  }
  
  int i = 0;
  
  while(text[i] != '\0') {
    while(text[i] == ' ' || text[i] == '\t') {
      i++;
    }
    
    if(text[i] == '\0') {
      break;
    }
    
    int start = i;
    
    while(text[i] != '\0' && text[i] != ' ' && text[i] != '\t') {
      i++;
    }
    
    if(tokenCount >= tokenCapacity) {
      if(tokenCapacity > INT_MAX / 2 / (int) sizeof(char*)) {
        FailOutOfMemory(-1);
      }
      
      tokenCapacity *= 2;
      tokens = CheckRealloc(tokens, (size_t) tokenCapacity * sizeof(char*), -1);
    }
    
    int len = i - start;
    
    tokens[tokenCount] = malloc(len + 1);
    
    if(tokens[tokenCount] == NULL) {
      FailOutOfMemory(-1);
    }
    
    memcpy(tokens[tokenCount], &text[start], len);
    tokens[tokenCount][len] = '\0';
    tokenCount++;
  }
  
  *outCount = tokenCount;
  return tokens;
}

void FreeTokens(char** tokens, int tokenCount) {
  for(int i = 0; i < tokenCount; i++) {
    free(tokens[i]);
  }
  
  free(tokens);
}

// Walk a format string for %s/%d/%f/%b specifiers, assigning one token per
// specifier (in order) into the matching destination variable, converted
// per its specifier. A destination with no token left to fill it, or whose
// token doesn't validly match its specifier, becomes NONE -- shared by
// OP_SCAN_STRING (input "<fmt>", ...) and OP_SSCANF (sscanf(src, "<fmt>", ...)).
void AssignScannedTokens(char** tokens, int tokenCount, const char* fmt,
    int* scanVarIndex, int* scanVarIsLocal, int scanVarCount) {
  int specifierIndex = 0;
  int fmtLen = fmt == NULL ? 0 : (int) strlen(fmt);
  
  for(int i = 0; i < fmtLen && specifierIndex < scanVarCount; i++) {
    if(fmt[i] != '%' || (fmt[i + 1] != 's' && fmt[i + 1] != 'd' && fmt[i + 1] != 'f' && fmt[i + 1] != 'b')) {
      continue;
    }
    
    char specifier = fmt[i + 1];
    i++;
    
    Variable* dest = ResolveVariable(scanVarIndex[specifierIndex], scanVarIsLocal[specifierIndex]);
    int haveToken = specifierIndex < tokenCount;
    
    if(specifier == 's') {
      if(haveToken) {
        strncpy(dest->strings[0], tokens[specifierIndex], dest->strSize);
        dest->strings[0][dest->strSize] = '\0';
        dest->isNone[0] = 0;
      } else {
        dest->isNone[0] = 1;
      }
    } else if(specifier == 'b') {
      if(haveToken && strcmp(tokens[specifierIndex], "true") == 0) {
        dest->numbers[0] = 1;
        dest->isNone[0] = 0;
      } else if(haveToken && strcmp(tokens[specifierIndex], "false") == 0) {
        dest->numbers[0] = 0;
        dest->isNone[0] = 0;
      } else {
        dest->isNone[0] = 1;
      }
    } else {
      char* end = NULL;
      double parsed = haveToken ? strtod(tokens[specifierIndex], &end) : 0;
      int validNumber = haveToken && end != tokens[specifierIndex] && *end == '\0';
      
      if(validNumber) {
        dest->numbers[0] = parsed;
        dest->isNone[0] = 0;
      } else {
        dest->isNone[0] = 1;
      }
    }
    
    specifierIndex++;
  }
  
  for(; specifierIndex < scanVarCount; specifierIndex++) {
    Variable* dest = ResolveVariable(scanVarIndex[specifierIndex], scanVarIsLocal[specifierIndex]);
    
    dest->isNone[0] = 1;
  }
}

// Assign one token per destination (in order), always as plain text -- no
// format string, no type conversion. Used by split(). A destination with no
// token left to fill it becomes NONE, same as AssignScannedTokens.
void AssignSplitTokens(char** tokens, int tokenCount, int* scanVarIndex, int* scanVarIsLocal, int scanVarCount) {
  for(int i = 0; i < scanVarCount; i++) {
    Variable* dest = ResolveVariable(scanVarIndex[i], scanVarIsLocal[i]);
    
    if(i < tokenCount) {
      strncpy(dest->strings[0], tokens[i], dest->strSize);
      dest->strings[0][dest->strSize] = '\0';
      dest->isNone[0] = 0;
    } else {
      dest->isNone[0] = 1;
    }
  }
}

// Real C sscanf()-style matching: walks 'fmt' and 'src' together. A literal
// character in fmt (not part of a %specifier) must match the corresponding
// character in src; whitespace in fmt matches any amount (including none)
// of whitespace in src, exactly like C's sscanf. At a %s/%d/%f/%b, leading
// whitespace in src is skipped, then a token is read and converted per its
// specifier. The moment anything fails to match or convert -- a literal
// mismatch, or a specifier with no valid value left to read -- that
// destination and every destination after it become NONE, mirroring how
// C's sscanf stops at the first failed conversion.
void RunSscanf(const char* fmt, const char* src, int* scanVarIndex, int* scanVarIsLocal, int scanVarCount) {
  int fi = 0;
  int si = 0;
  int varIndex = 0;
  int failed = 0;
  
  while(fmt[fi] != '\0' && !failed) {
    if(fmt[fi] == '%' && fmt[fi + 1] == '%') {
      if(src[si] == '%') {
        si++;
        fi += 2;
      } else {
        failed = 1;
      }
      continue;
    }
    
    if(fmt[fi] == '%' && (fmt[fi + 1] == 's' || fmt[fi + 1] == 'd' || fmt[fi + 1] == 'f' || fmt[fi + 1] == 'b')) {
      char specifier = fmt[fi + 1];
      
      fi += 2;
      
      while(isspace((unsigned char) src[si])) {
        si++;
      }
      
      Variable* dest = ResolveVariable(scanVarIndex[varIndex], scanVarIsLocal[varIndex]);
      
      if(specifier == 's') {
        int start = si;
        
        while(src[si] != '\0' && !isspace((unsigned char) src[si])) {
          si++;
        }
        
        if(si == start) {
          dest->isNone[0] = 1;
          failed = 1;
        } else {
          int len = si - start;
          int copyLen = len < dest->strSize ? len : dest->strSize;
          
          memcpy(dest->strings[0], src + start, copyLen);
          dest->strings[0][copyLen] = '\0';
          dest->isNone[0] = 0;
        }
      } else if(specifier == 'b') {
        int len = (int) strlen(src + si);
        
        if(len >= 4 && strncmp(src + si, "true", 4) == 0 && (len == 4 || isspace((unsigned char) src[si + 4]))) {
          dest->numbers[0] = 1;
          dest->isNone[0] = 0;
          si += 4;
        } else if(len >= 5 && strncmp(src + si, "false", 5) == 0 && (len == 5 || isspace((unsigned char) src[si + 5]))) {
          dest->numbers[0] = 0;
          dest->isNone[0] = 0;
          si += 5;
        } else {
          dest->isNone[0] = 1;
          failed = 1;
        }
      } else if(specifier == 'd') {
        char* end = NULL;
        errno = 0;
        long value = strtol(src + si, &end, 10);
        
        if(errno == ERANGE || end == src + si || value < INT_MIN || value > INT_MAX) {
          dest->isNone[0] = 1;
          failed = 1;
        } else {
          dest->numbers[0] = value;
          dest->isNone[0] = 0;
          si = (int) (end - src);
        }
      } else {
        char* end = NULL;
        double value = strtod(src + si, &end);
        
        if(end == src + si) {
          dest->isNone[0] = 1;
          failed = 1;
        } else {
          dest->numbers[0] = value;
          dest->isNone[0] = 0;
          si = (int) (end - src);
        }
      }
      
      varIndex++;
      continue;
    }
    
    if(isspace((unsigned char) fmt[fi])) {
      while(isspace((unsigned char) src[si])) {
        si++;
      }
      
      fi++;
      continue;
    }
    
    if(src[si] == fmt[fi]) {
      si++;
      fi++;
    } else {
      failed = 1;
    }
  }
  
  for(; varIndex < scanVarCount; varIndex++) {
    Variable* dest = ResolveVariable(scanVarIndex[varIndex], scanVarIsLocal[varIndex]);
    
    dest->isNone[0] = 1;
  }
}

static char* ReadLine(FILE* stream) {
  char* line = NULL;
  size_t length = 0;
  size_t capacity = 0;
  int character;
  
  while((character = fgetc(stream)) != EOF) {
    if(length + 1 >= capacity) {
      size_t nextCapacity = capacity ? capacity * 2 : 128;
      if(nextCapacity <= capacity) {
        free(line);
        return NULL;
      }
      
      char* resized = realloc(line, nextCapacity);
      if(resized == NULL) {
        free(line);
        return NULL;
      }
      
      line = resized;
      capacity = nextCapacity;
    }
    
    line[length++] = (char) character;
    if(character == '\n') {
      break;
    }
  }
  
  if(length == 0) {
    free(line);
    return NULL;
  }
  
  line[length] = '\0';
  return line;
}

// ---- Dictionaries ----

// Stack of dictionary values whose type is only known at run time, see
// OP_DICT_GET_DYN.
#define MAX_DYN_STACK 256

typedef struct {
  VarType type;
  double number;
  char* string;
  
  // A copy of the dictionary, for a value that is a dictionary
  Dict* dict;
} DynValue;

DynValue dynStack[MAX_DYN_STACK];
int dynStackTop = 0;

// Stack of references to dictionaries, see OP_DICT_REF_VAR. 'name' is what
// the dictionary is called in error messages.
#define MAX_DICT_REF_STACK 256

typedef struct {
  Dict* dict;
  
  // True for a temporary dictionary that nobody else owns
  int owned;
  
  char name[96];
} DictRef;

DictRef dictRefStack[MAX_DICT_REF_STACK];
int dictRefTop = 0;

// A temporary dictionary that was just popped off the reference stack. It is
// freed the next time a dictionary is looked up, so the instruction that
// popped it can still read it.
Dict* pendingDictFree = NULL;

void DictRefPush(Dict* dict, int owned, const char* name, int line) {
  if(dictRefTop >= MAX_DICT_REF_STACK) {
    printf("%s (%d) : Stack overflow: dictionary expression nesting too deep\n", LocationFile(line), LocationLine(line));
    exit(1);
  }
  
  DictRef* ref = &dictRefStack[dictRefTop++];
  
  ref->dict = dict;
  ref->owned = owned;
  snprintf(ref->name, sizeof(ref->name), "%s", name);
}

// Take the top reference off the stack. A temporary dictionary stays valid
// until the next dictionary instruction.
DictRef* DictRefPop() {
  if(pendingDictFree != NULL) {
    DictFree(pendingDictFree);
    pendingDictFree = NULL;
  }
  
  DictRef* ref = &dictRefStack[--dictRefTop];
  
  if(ref->owned) {
    pendingDictFree = ref->dict;
  }
  
  return ref;
}

// The dictionary an OP_DICT_* instruction works on, and in 'name' what to call
// it in messages. For an array of dictionaries the element index is popped
// off the numeric stack, which means this has to run after the instruction
// has popped everything else it needs from that stack (the index was pushed
// before them).
Dict* ResolveDict(Instruction* instruction, const char** name) {
  if(instruction->viaRef) {
    if(instruction->keepRef) {
      DictRef* top = &dictRefStack[dictRefTop - 1];
      
      *name = top->name;
      
      return top->dict;
    }
    
    DictRef* ref = DictRefPop();
    
    *name = ref->name;
    
    return ref->dict;
  }
  
  if(pendingDictFree != NULL) {
    DictFree(pendingDictFree);
    pendingDictFree = NULL;
  }
  
  Variable* v = ResolveVariable(instruction->varIndex, instruction->isLocal);
  int index = 0;
  
  if(instruction->destIsArray) {
    index = CheckBounds(Pop(), v->arraySize, instruction->line);
  }
  
  *name = v->name;
  
  return v->dicts[index];
}

// The key of a dictionary instruction: its literal, or the text popped off
// the string-value stack. The text stays valid until the next string is
// pushed.
const char* ResolveDictKey(Instruction* instruction) {
  if(instruction->keyFromStack) {
    stringValueStackTop--;
    
    if(stringValueStackIsNone[stringValueStackTop]) {
      printf("%s (%d) : A dictionary key cannot be NONE\n", LocationFile(instruction->line), LocationLine(instruction->line));
      exit(1);
    }
    
    return stringValueStack[stringValueStackTop];
  }
  
  return instruction->stringLiteral;
}

// Entry for 'key', stopping the program with an error if it does not exist
DictEntry* RequireDictEntry(Instruction* instruction, Dict* dict, const char* name, const char* key) {
  DictEntry* entry = DictFind(dict, key);
  
  if(entry == NULL) {
    printf("%s (%d) : Key \"%s\" not found in dictionary '%s'\n", LocationFile(instruction->line), LocationLine(instruction->line), key, name);
    exit(1);
  }
  
  return entry;
}

// Store a dictionary under 'key', or stop with an error if that would nest
// dictionaries too deep
void SetDictChildOrFail(Instruction* instruction, Dict* dict, const char* key, Dict* child) {
  if(!DictSetChild(dict, key, child)) {
    printf("%s (%d) : Dictionaries can only be nested %d levels deep\n", LocationFile(instruction->line), LocationLine(instruction->line), MAX_DICT_DEPTH);
    exit(1);
  }
}

// Stop with "Key "k" of dictionary 'd' holds a str, <what is needed>"
void DictTypeError(Instruction* instruction, const char* key, const char* name, DictEntry* entry, const char* needed) {
  printf("%s (%d) : Key \"%s\" of dictionary '%s' holds %s, %s\n", LocationFile(instruction->line), LocationLine(instruction->line), key, name, DictTypeNameWithArticle(entry->type), needed);
  exit(1);
}

// Write a number the way print does: an int without decimals, a float as %g
void WriteDictNumber(DictEntry* entry, char* piece) {
  if(entry->type == VAR_INT) {
    FormatIntValue(entry->number, piece, 64);
  } else {
    sprintf(piece, "%g", entry->number);
  }
}

// Write text between double quotes, with " and \ and newlines escaped
void WriteQuoted(const char* text) {
  printf("\"");
  
  for(const char* c = text; *c != '\0'; c++) {
    if(*c == '"' || *c == '\\') {
      printf("\\%c", *c);
    } else if(*c == '\n') {
      printf("\\n");
    } else {
      printf("%c", *c);
    }
  }
  
  printf("\"");
}

// Write a dictionary as text, like {"name": "Delfin", "age": 30}, without a
// new line at the end
void WriteDictText(Dict* dict) {
  printf("{");
  
  for(int i = 0; i < dict->count; i++) {
    DictEntry* entry = &dict->entries[i];
    
    if(i > 0) {
      printf(", ");
    }
    
    WriteQuoted(entry->key);
    printf(": ");
    
    if(entry->type == VAR_STR) {
      WriteQuoted(entry->string);
    } else if(entry->type == VAR_NONE) {
      printf("NONE");
    } else if(entry->type == VAR_BOOL) {
      printf("%s", entry->number != 0 ? "true" : "false");
    } else if(entry->type == VAR_DICT) {
      WriteDictText(entry->child);
    } else {
      char piece[64];
      
      WriteDictNumber(entry, piece);
      printf("%s", piece);
    }
  }
  
  printf("}");
}

void VMRun(Instruction* code, int count, char* filename) {
  int ip = 0;
  
  currentFilename = filename;
  
  InitVariableStorage();
  srand((unsigned int) time(NULL));
  
  Instruction* ins;
  while(ip < count) {
    ins = &code[ip++];
    
    switch(ins->opcode) {
      case OP_PRINT:
        printf("%s\n", ins->text);
        break;
      case OP_PRINT_VALUE: {
        double value = Pop();
        
        if(ins->propagateNone && lastPushedIsNone) {
          printf("NONE\n");
        } else if(ins->valueType == VAR_FLOAT) {
          if(ins->dictOp == 1 && value == floor(value) && value > -1e15 && value < 1e15) {
            // Math on dictionary numbers: a whole result is written without
            // exponent, like the int it most likely is
            printf("%.0f\n", value == 0 ? 0.0 : value);
          } else {
            printf("%g\n", value);
          }
        } else if(ins->valueType == VAR_BOOL) {
          printf("%s\n", value != 0 ? "true" : "false");
        } else {
          char piece[64];
          
          FormatIntValue(value, piece, sizeof(piece));
          printf("%s\n", piece);
        }
        break;
      }
      case OP_PRINT_STR_VAR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        int idx = 0;
        
        if(ins->destIsArray) {
          idx = CheckBounds(Pop(), v->arraySize, ins->line);
        }
        
        if(v->isNone[idx]) {
          printf("NONE\n");
        } else {
          printf("%s\n", v->strings[idx]);
        }
        break;
      }
      case OP_DECLARE_INT:
      case OP_DECLARE_FLOAT:
      case OP_DECLARE_BOOL: {
        Variable* v = ins->isLocal ? BindLocalSlot(ins->varIndex) : &variables[ins->varIndex];
        
        FreeVariableStorage(v);
        
        strncpy(v->name, ins->text, TOKEN_MAX_LEN - 1);
        v->name[TOKEN_MAX_LEN - 1] = '\0';
        
        if(ins->opcode == OP_DECLARE_INT) {
          v->type = VAR_INT;
        } else if(ins->opcode == OP_DECLARE_FLOAT) {
          v->type = VAR_FLOAT;
        } else {
          v->type = VAR_BOOL;
        }
        
        int size = ins->isArray ? ins->arraySize : 1;
        
        v->isArray = ins->isArray;
        v->arraySize = size;
        
        AllocateNumberStorage(v, size, ins->line);
        
        if(ins->isArray) {
          if(ins->arrayBindMode) {
            // Parameter bind: caller has already pushed exactly one value
            // per element, in order (a broadcast-style call expands to N
            // identical pushes on the caller's side -- see
            // ParseFunctionCallArgs). Pop them back out in reverse so
            // element 0 ends up with the first value that was pushed.
            for(int i = size - 1; i >= 0; i--) {
              v->isNone[i] = Pop() != 0;
              v->numbers[i] = Pop();
            }
          } else {
            // Every element starts as NONE; a broadcast/list initializer, if
            // any, is applied afterward through separate instructions
            for(int i = 0; i < size; i++) {
              v->isNone[i] = 1;
            }
          }
        } else if(ins->storeNone) {
          v->isNone[0] = 1;
        } else {
          // Scalar: pop its single initializer value (also used to bind a
          // numeric parameter -- the caller already pushed the argument
          // value before jumping in)
          v->numbers[0] = Pop();
          v->isNone[0] = ins->propagateNone ? lastPushedIsNone : 0;
        }
        
        variableCount++;
        break;
      }
      case OP_DECLARE_STR: {
        Variable* v = ins->isLocal ? BindLocalSlot(ins->varIndex) : &variables[ins->varIndex];
        
        FreeVariableStorage(v);
        
        strncpy(v->name, ins->text, TOKEN_MAX_LEN - 1);
        v->name[TOKEN_MAX_LEN - 1] = '\0';
        
        v->type = VAR_STR;
        
        int size = ins->isArray ? ins->arraySize : 1;
        int strSize = ins->strSize > 0 ? ins->strSize : (MAX_STR_LEN - 1);
        
        v->isArray = ins->isArray;
        v->arraySize = size;
        v->strSize = strSize;
        
        AllocateStringStorage(v, size, strSize, ins->line);
        
        if(ins->isArray) {
          if(ins->arrayBindMode) {
            // Parameter bind: caller has already pushed exactly one string
            // per element, in order (a broadcast-style call expands to N
            // identical pushes on the caller's side). Pop them back out in
            // reverse so element 0 ends up with the first one pushed.
            for(int i = size - 1; i >= 0; i--) {
              int isNone = Pop() != 0;
              
              stringValueStackTop--;
              
              strncpy(v->strings[i], stringValueStack[stringValueStackTop], strSize);
              v->strings[i][strSize] = '\0';
              v->isNone[i] = isNone;
            }
          } else {
            // Every element starts as NONE; a broadcast/list initializer, if
            // any, is applied afterward through separate instructions
            for(int i = 0; i < size; i++) {
              v->isNone[i] = 1;
            }
          }
        } else if(ins->storeNone) {
          v->isNone[0] = 1;
        } else {
          // Scalar: copy its single initializer string (also used to bind a
          // string parameter, or receive a function's string return value,
          // via sourceFromArgStack inside ResolveStoreSource)
          int isNone = 0;
          
          char* value = ResolveStoreSource((*ins), &isNone);
          
          strncpy(v->strings[0], value, strSize);
          v->strings[0][strSize] = '\0';
          free(value);
          
          v->isNone[0] = isNone;
        }
        
        variableCount++;
        break;
      }
      case OP_STORE_VAR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        
        // Overwrite an existing scalar int, float, or bool variable
        if(ins->storeNone) {
          v->isNone[0] = 1;
        } else {
          v->numbers[0] = Pop();
          v->isNone[0] = ins->propagateNone ? lastPushedIsNone : 0;
        }
        break;
      }
      case OP_STORE_STR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        
        if(ins->storeNone) {
          int destIdx = 0;
          
          if(ins->destIsArray) {
            destIdx = CheckBounds(Pop(), v->arraySize, ins->line);
          }
          
          v->strings[destIdx][0] = '\0';
          v->isNone[destIdx] = 1;
        } else {
          // Resolve the source (and pop its index, if it's an array element)
          // BEFORE popping the destination index: the source index, if any,
          // was pushed after the destination index and sits on top of it.
          // The result is truncated to fit the destination's own strSize
          // afterward -- resolving itself is never truncated up front.
          int maxLen = v->strSize;
          int isNone = 0;
          
          char* value = ResolveStoreSource((*ins), &isNone);
          
          int destIdx = 0;
          
          if(ins->destIsArray) {
            destIdx = CheckBounds(Pop(), v->arraySize, ins->line);
          }
          
          strncpy(v->strings[destIdx], value, maxLen);
          v->strings[destIdx][maxLen] = '\0';
          
          v->isNone[destIdx] = isNone;
          
          free(value);
        }
        break;
      }
      case OP_PUSH_NUMBER:
        Push(ins->numberValue);
        lastPushedIsNone = ins->storeNone;
        break;
      case OP_PUSH_VAR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        
        Push(v->numbers[0]);
        lastPushedIsNone = v->isNone[0];
        break;
      }
      case OP_PUSH_ARR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        int idx = CheckBounds(Pop(), v->arraySize, ins->line);
        
        Push(v->numbers[idx]);
        lastPushedIsNone = v->isNone[idx];
        break;
      }
      case OP_STORE_ARR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        
        if(ins->storeNone) {
          int idx = CheckBounds(Pop(), v->arraySize, ins->line);
          
          v->isNone[idx] = 1;
        } else {
          double value = Pop();
          int idx = CheckBounds(Pop(), v->arraySize, ins->line);
          
          v->numbers[idx] = value;
          v->isNone[idx] = ins->propagateNone ? lastPushedIsNone : 0;
        }
        break;
      }
      case OP_BROADCAST_ARR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        
        // Fill every element of the array with the same value, evaluated once.
        // Keeps bytecode size constant regardless of array size.
        double value = 0;
        int noneFlag = 1;
        
        if(!ins->storeNone) {
          value = Pop();
          noneFlag = ins->propagateNone ? lastPushedIsNone : 0;
        }
        
        int size = v->arraySize;
        
        for(int i = 0; i < size; i++) {
          v->numbers[i] = value;
          v->isNone[i] = noneFlag;
        }
        break;
      }
      case OP_BROADCAST_STR_ARR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        
        // Fill every element of a string array with the same text, resolved
        // once and truncated to the array's own strSize.
        int maxLen = v->strSize;
        char* buffer;
        int noneFlag;
        
        if(ins->storeNone) {
          buffer = DupString("");
          noneFlag = 1;
        } else {
          buffer = ResolveStoreSource((*ins), &noneFlag);
        }
        
        int size = v->arraySize;
        
        for(int i = 0; i < size; i++) {
          strncpy(v->strings[i], buffer, maxLen);
          v->strings[i][maxLen] = '\0';
          v->isNone[i] = noneFlag;
        }
        
        free(buffer);
        break;
      }
      case OP_ADD: {
        double b = Pop();
        double a = Pop();
        
        Push(a + b);
        lastPushedIsNone = 0;
        break;
      }
      case OP_SUB: {
        double b = Pop();
        double a = Pop();
        
        Push(a - b);
        lastPushedIsNone = 0;
        break;
      }
      case OP_MUL: {
        double b = Pop();
        double a = Pop();
        
        Push(a * b);
        lastPushedIsNone = 0;
        break;
      }
      case OP_DIV: {
        double b = Pop();
        double a = Pop();
        
        if(b == 0) {
          printf("%s (%d) : Division by zero\n", LocationFile(ins->line), LocationLine(ins->line));
          exit(1);
        }
        
        Push(a / b);
        lastPushedIsNone = 0;
        break;
      }
      case OP_IDIV: {
        double b = Pop();
        double a = Pop();
        
        if(b == 0) {
          printf("%s (%d) : Division by zero\n", LocationFile(ins->line), LocationLine(ins->line));
          exit(1);
        }
        
        // int values are exactly representable as doubles; truncating the
        // quotient toward zero avoids both 32-bit long overflow and the
        // INT_MIN / -1 hardware trap.
        Push(trunc(a / b));
        lastPushedIsNone = 0;
        break;
      }
      case OP_CMP_GT: {
        double b = Pop();
        double a = Pop();
        
        Push(a > b ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_CMP_LT: {
        double b = Pop();
        double a = Pop();
        
        Push(a < b ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_CMP_EQ: {
        double b = Pop();
        double a = Pop();
        
        Push(a == b ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_CMP_GE: {
        double b = Pop();
        double a = Pop();
        
        Push(a >= b ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_CMP_LE: {
        double b = Pop();
        double a = Pop();
        
        Push(a <= b ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_CMP_NE: {
        double b = Pop();
        double a = Pop();
        
        Push(a != b ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_AND: {
        double b = Pop();
        double a = Pop();
        
        Push((a != 0 && b != 0) ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_OR: {
        double b = Pop();
        double a = Pop();
        
        Push((a != 0 || b != 0) ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_NOT: {
        double a = Pop();
        
        Push(a == 0 ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_JUMP:
        ip = ins->jumpTarget;
        break;
      case OP_JUMP_IF_FALSE: {
        double condition = Pop();
        
        if(condition == 0) {
          ip = ins->jumpTarget;
        }
        break;
      }
      case OP_ADD_CONST_SCALAR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        v->numbers[0] += ins->numberValue;
        v->isNone[0] = 0;
        lastPushedIsNone = 0;
        break;
      }
      case OP_SUB_CONST_SCALAR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        v->numbers[0] -= ins->numberValue;
        v->isNone[0] = 0;
        lastPushedIsNone = 0;
        break;
      }
      case OP_JMP_IF_VAR_LT_CONST: { Variable* v = ResolveVariable(ins->varIndex, ins->isLocal); if(!(v->numbers[0] < ins->numberValue)) ip = ins->jumpTarget; break; }
      case OP_JMP_IF_VAR_LE_CONST: { Variable* v = ResolveVariable(ins->varIndex, ins->isLocal); if(!(v->numbers[0] <= ins->numberValue)) ip = ins->jumpTarget; break; }
      case OP_JMP_IF_VAR_GT_CONST: { Variable* v = ResolveVariable(ins->varIndex, ins->isLocal); if(!(v->numbers[0] > ins->numberValue)) ip = ins->jumpTarget; break; }
      case OP_JMP_IF_VAR_GE_CONST: { Variable* v = ResolveVariable(ins->varIndex, ins->isLocal); if(!(v->numbers[0] >= ins->numberValue)) ip = ins->jumpTarget; break; }
      case OP_JMP_IF_VAR_EQ_CONST: { Variable* v = ResolveVariable(ins->varIndex, ins->isLocal); if(!(v->numbers[0] == ins->numberValue)) ip = ins->jumpTarget; break; }
      case OP_JMP_IF_VAR_NE_CONST: { Variable* v = ResolveVariable(ins->varIndex, ins->isLocal); if(!(v->numbers[0] != ins->numberValue)) ip = ins->jumpTarget; break; }

      case OP_POP:
        Pop();
        break;
      case OP_DUP: {
        // Duplicate the top of the eval stack without consuming it -- used
        // to replicate a once-evaluated broadcast value across every slot
        // of an array parameter, without re-evaluating the expression.
        double top = stack[stackTop - 1];
        int wasNone = lastPushedIsNone;
        
        Push(top);
        lastPushedIsNone = wasNone;
        break;
      }
      case OP_DUP_ARRAY_ARG_VALUE: {
        // Array-argument values are staged as [value, NONE flag] pairs.
        // Duplicate the value beneath the most recently pushed flag so a
        // broadcast expression is evaluated once but each element retains
        // its own adjacent flag for the callee's reverse-order pop.
        double value = stack[stackTop - 2];
        int wasNone = lastPushedIsNone;
        
        Push(value);
        lastPushedIsNone = wasNone;
        break;
      }
      case OP_PUSH_LAST_NONE_FLAG: {
        // valueType == VAR_STR reads the NONE flag of the top string-value
        // stack slot, used when staging string array arguments.
        int result = ins->valueType == VAR_STR ?
          stringValueStackIsNone[stringValueStackTop - 1] : lastPushedIsNone;
        
        if(ins->numberValue != 0) {
          result = !result;
        }
        
        Push(result ? 1 : 0);
        break;
      }
      case OP_STR_IS_NONE:
      case OP_STR_IS_NOT_NONE: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        int idx = 0;
        
        if(ins->destIsArray) {
          idx = CheckBounds(Pop(), v->arraySize, ins->line);
        }
        
        int isNone = v->isNone[idx];
        
        Push((ins->opcode == OP_STR_IS_NONE ? isNone : !isNone) ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_CMP_STR_EQ:
      case OP_CMP_STR_NE: {
        // Both operands were pushed through the general string-value stack
        // (literal, variable, array element, function call, or input all go
        // through the same path -- see ParseStringValue), so this compares
        // by plain text content, the same way general numeric "==" doesn't
        // special-case NONE either (only the dedicated "== NONE" form does).
        stringValueStackTop--;
        char* rhs = stringValueStack[stringValueStackTop];
        
        stringValueStackTop--;
        char* lhs = stringValueStack[stringValueStackTop];
        
        int equal = strcmp(lhs, rhs) == 0;
        
        Push((ins->opcode == OP_CMP_STR_EQ ? equal : !equal) ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_STR_VALUE_IS_NONE:
      case OP_STR_VALUE_IS_NOT_NONE: {
        // Generalized form of OP_STR_IS_NONE that works for any string
        // value, not just a plain variable -- needed since a function call
        // or input result has no variable to check isNone on directly.
        stringValueStackTop--;
        int isNone = stringValueStackIsNone[stringValueStackTop];
        
        Push((ins->opcode == OP_STR_VALUE_IS_NONE ? isNone : !isNone) ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_CALL:
        // Whatever the callee's final value-producing (*ins) sets is the
        // NONE status of its return value; don't let a flag from before the
        // call leak through.
        lastPushedIsNone = 0;
        PushCallFrame(ip, ins->line);
        ip = ins->jumpTarget;
        break;
      case OP_RETURN:
        ip = PopCallFrame();
        break;
      case OP_RETURN_ARR:
      case OP_RETURN_STR_ARR: {
        // Copy the local array being returned into its own independent
        // buffer BEFORE the call frame is torn down (the local's own storage
        // gets freed as part of that), then hand the buffer to the caller
        // through returnedArrStack. Whoever consumes it on the caller side
        // is responsible for freeing it.
        if(returnedArrStackTop >= MAX_RETURNED_ARR_STACK) {
          printf("%s (%d) : Stack overflow: too many nested array returns\n", LocationFile(ins->line), LocationLine(ins->line));
          exit(1);
        }
        
        Variable* src = ResolveVariable(ins->varIndex, ins->isLocal);
        Variable* buffer = calloc(1, sizeof(Variable));
        
        if(buffer == NULL) {
          FailOutOfMemory(ins->line);
        }
        
        buffer->type = src->type;
        buffer->arraySize = src->arraySize;
        buffer->strSize = src->strSize;
        
        if(ins->opcode == OP_RETURN_ARR) {
          AllocateNumberStorage(buffer, src->arraySize, ins->line);
          
          for(int i = 0; i < src->arraySize; i++) {
            buffer->numbers[i] = src->numbers[i];
            buffer->isNone[i] = src->isNone[i];
          }
        } else {
          AllocateStringStorage(buffer, src->arraySize, src->strSize, ins->line);
          
          for(int i = 0; i < src->arraySize; i++) {
            strncpy(buffer->strings[i], src->strings[i], src->strSize);
            buffer->strings[i][src->strSize] = '\0';
            buffer->isNone[i] = src->isNone[i];
          }
        }
        
        returnedArrStack[returnedArrStackTop++] = buffer;
        
        ip = PopCallFrame();
        break;
      }
      case OP_CAPTURE_RETURNED_ARR:
      case OP_CAPTURE_RETURNED_STR_ARR: {
        // Assigning a call's array return into a real variable: adopt the
        // returned buffer's contents into the destination (which has already
        // been freshly allocated by a preceding OP_DECLARE_*), then free the
        // now-unneeded temporary buffer.
        Variable* dest = ins->isLocal ? BindLocalSlot(ins->varIndex) : &variables[ins->varIndex];
        
        returnedArrStackTop--;
        Variable* src = returnedArrStack[returnedArrStackTop];
        
        for(int i = 0; i < dest->arraySize; i++) {
          dest->isNone[i] = src->isNone[i];
          
          if(ins->opcode == OP_CAPTURE_RETURNED_ARR) {
            dest->numbers[i] = src->numbers[i];
          } else {
            strncpy(dest->strings[i], src->strings[i], dest->strSize);
            dest->strings[i][dest->strSize] = '\0';
          }
        }
        
        FreeVariableStorage(src);
        free(src);
        break;
      }
      case OP_INDEX_RETURNED_ARR: {
        // A call's array return, indexed immediately (e.g. buildArr()[0])
        // without ever being stored in a named variable: pull out just the
        // requested element, then the whole temporary buffer is discarded.
        returnedArrStackTop--;
        Variable* src = returnedArrStack[returnedArrStackTop];
        
        int idx = CheckBounds(Pop(), src->arraySize, ins->line);
        
        Push(src->numbers[idx]);
        lastPushedIsNone = src->isNone[idx];
        
        FreeVariableStorage(src);
        free(src);
        break;
      }
      case OP_INDEX_RETURNED_STR_ARR: {
        returnedArrStackTop--;
        Variable* src = returnedArrStack[returnedArrStackTop];
        
        int idx = CheckBounds(Pop(), src->arraySize, ins->line);
        
        PushStringValue(src->strings[idx], ins->line);
        stringValueStackIsNone[stringValueStackTop - 1] = src->isNone[idx];
        
        FreeVariableStorage(src);
        free(src);
        break;
      }
      case OP_DISCARD_RETURNED_ARR: {
        // The array return was used as a bare statement, or otherwise never
        // consumed -- just free it.
        returnedArrStackTop--;
        Variable* src = returnedArrStack[returnedArrStackTop];
        
        FreeVariableStorage(src);
        free(src);
        break;
      }
      case OP_PUSH_STRING_VALUE: {
        if(ins->storeNone) {
          PushStringValue("", ins->line);
          stringValueStackIsNone[stringValueStackTop - 1] = 1;
        } else {
          int isNone = 0;
          
          char* value = ResolveStoreSource((*ins), &isNone);
          
          PushStringValue(value, ins->line);
          stringValueStackIsNone[stringValueStackTop - 1] = isNone;
          
          free(value);
        }
        
        break;
      }
      case OP_POP_STRING_VALUE:
        stringValueStackTop--;
        break;
      case OP_DUP_STRING_VALUE: {
        // Same idea as OP_DUP, but for the string-value stack: replicate a
        // once-evaluated broadcast string across every slot of a string
        // array parameter, without re-evaluating (and possibly re-running
        // a function call) for every element.
        PushStringValue(stringValueStack[stringValueStackTop - 1], ins->line);
        stringValueStackIsNone[stringValueStackTop - 1] = stringValueStackIsNone[stringValueStackTop - 2];
        break;
      }
      case OP_PUSH_ARR_ELEMENT_TO_STAGE: {
        // Push one specific element of an existing array variable onto the
        // eval stack, used when a caller passes an existing array as an
        // argument (each element is staged this way, in order).
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        
        Push(v->numbers[ins->elementIndex]);
        lastPushedIsNone = v->isNone[ins->elementIndex];
        break;
      }
      case OP_PUSH_STR_ARR_ELEMENT_TO_STAGE: {
        // Same as above, for a string array's element, staged onto the
        // string-value stack instead.
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        
        PushStringValue(v->strings[ins->elementIndex], ins->line);
        stringValueStackIsNone[stringValueStackTop - 1] = v->isNone[ins->elementIndex];
        break;
      }
      case OP_PRINT_STRING_VALUE: {
        stringValueStackTop--;
        
        if(stringValueStackIsNone[stringValueStackTop]) {
          printf("NONE\n");
        } else {
          printf("%s\n", stringValueStack[stringValueStackTop]);
        }
        break;
      }
      case OP_INPUT_STR: {
        if(ins->hasPrompt) {
          int promptIsNone = 0;
          
          char* prompt = ResolveStoreSource((*ins), &promptIsNone);
          
          // No trailing newline on purpose, so the person types right after
          // the prompt on the same line, same feel as most other languages'
          // input(prompt). Flush explicitly since stdout may be fully
          // buffered (not line-buffered) once it isn't a live terminal,
          // and the read below would otherwise block before the prompt
          // ever became visible.
          printf("%s", promptIsNone ? "NONE" : prompt);
          fflush(stdout);
          
          free(prompt);
        }
        
        char* line = ReadLine(stdin);
        
        if(line == NULL) {
          // EOF or a read error: nothing meaningful was entered
          PushStringValue("", ins->line);
          stringValueStackIsNone[stringValueStackTop - 1] = 1;
        } else {
          line[strcspn(line, "\r\n")] = '\0';
          
          PushStringValue(line, ins->line);
          stringValueStackIsNone[stringValueStackTop - 1] = 0;
        }
        
        free(line);
        break;
      }
      case OP_FORMAT_ARG_BEGIN: {
        if(formatArgListTop >= MAX_FORMAT_NESTING) {
          printf("%s (%d) : Stack overflow: too many nested format() calls\n", LocationFile(ins->line), LocationLine(ins->line));
          exit(1);
        }
        
        BeginFormatArgs();
        break;
      }
      case OP_FORMAT_ARG: {
        if(ins->valueType == VAR_STR) {
          stringValueStackTop--;
          
          PushFormatArg(VAR_STR, 0, stringValueStackIsNone[stringValueStackTop], stringValueStack[stringValueStackTop]);
        } else {
          double value = Pop();
          int isNone = ins->propagateNone ? lastPushedIsNone : 0;
          VarType argType = ins->valueType;
          
          // Math on dictionary numbers is a float, but a whole result is
          // given on as the int it most likely is
          if(ins->dictOp == 1 && argType == VAR_FLOAT && value == floor(value) && value >= -2147483648.0 && value <= 2147483647.0) {
            argType = VAR_INT;
          }
          
          PushFormatArg(argType, value, isNone, NULL);
        }
        break;
      }
      case OP_FORMAT_STRING: {
        int fmtIsNone = 0;
        char* fmt = ResolveStoreSource((*ins), &fmtIsNone);
        
        FormatArgList* list = &formatArgListStack[formatArgListTop - 1];
        
        char* result = fmtIsNone ? DupString("NONE") : BuildFormattedString(fmt, list, ins->line);
        
        FreeFormatArgList(list);
        formatArgListTop--;
        
        PushStringValue(result, ins->line);
        stringValueStackIsNone[stringValueStackTop - 1] = 0;
        
        free(fmt);
        free(result);
        break;
      }
      case OP_CALL_BUILTIN: {
        FormatArgList* list = &formatArgListStack[formatArgListTop - 1];
        
        RunBuiltin(ins->builtinId, list, ins->line);
        
        FreeFormatArgList(list);
        formatArgListTop--;
        break;
      }
      case OP_DECLARE_DICT: {
        Variable* v = ins->isLocal ? BindLocalSlot(ins->varIndex) : &variables[ins->varIndex];
        
        FreeVariableStorage(v);
        
        strncpy(v->name, ins->text, TOKEN_MAX_LEN - 1);
        v->name[TOKEN_MAX_LEN - 1] = '\0';
        
        int size = ins->isArray ? ins->arraySize : 1;
        
        v->type = VAR_DICT;
        v->isArray = ins->isArray;
        v->arraySize = size;
        
        // A function parameter: the dictionary the caller passed (a copy it
        // made, on the reference stack) becomes this variable
        if(ins->sourceFromArgStack) {
          DictRef* passed = &dictRefStack[--dictRefTop];
          
          v->dicts = calloc(1, sizeof(Dict*));
          
          if(v->dicts == NULL) {
            FailOutOfMemory(ins->line);
          }
          
          v->dicts[0] = passed->owned ? passed->dict : DictClone(passed->dict);
          
          variableCount++;
          break;
        }
        
        CheckAllocationSize(size, sizeof(Dict*) + sizeof(Dict), ins->line);
        
        v->dicts = calloc(size, sizeof(Dict*));
        
        if(v->dicts == NULL) {
          printf("%s (%d) : Failed to allocate array of size %d\n", LocationFile(ins->line), LocationLine(ins->line), size);
          exit(1);
        }
        
        for(int i = 0; i < size; i++) {
          v->dicts[i] = DictCreate();
        }
        
        variableCount++;
        break;
      }
      case OP_DICT_SET_NUM: {
        double value = Pop();
        int valueIsNone = ins->propagateNone && lastPushedIsNone;
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        
        if(valueIsNone) {
          DictSetNone(dict, key);
        } else if(ins->valueType == VAR_BOOL) {
          DictSetNumber(dict, key, VAR_BOOL, value != 0 ? 1 : 0);
        } else if(ins->valueType == VAR_INT) {
          DictSetNumber(dict, key, VAR_INT, value);
        } else if(ins->dictOp == 1 && value == floor(value) && value >= -2147483648.0 && value <= 2147483647.0) {
          // Math on dictionary numbers: a whole result is stored as an int
          DictSetNumber(dict, key, VAR_INT, value);
        } else {
          DictSetNumber(dict, key, VAR_FLOAT, value);
        }
        break;
      }
      case OP_DICT_SET_STR: {
        stringValueStackTop--;
        
        int valueIsNone = stringValueStackIsNone[stringValueStackTop];
        char* value = stringValueStack[stringValueStackTop];
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        
        if(valueIsNone) {
          DictSetNone(dict, key);
        } else {
          DictSetString(dict, key, value);
        }
        break;
      }
      case OP_DICT_SET_NONE: {
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        
        DictSetNone(dict, key);
        break;
      }
      case OP_DICT_SET_NEWDICT: {
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        
        SetDictChildOrFail(&(*ins), dict, key, DictCreate());
        break;
      }
      case OP_DICT_GET_NUM:
      case OP_DICT_GET_STR: {
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        DictEntry* entry = RequireDictEntry(&(*ins), dict, name, key);
        
        if(ins->opcode == OP_DICT_GET_STR) {
          if(entry->type == VAR_NONE) {
            PushStringValue("", ins->line);
            stringValueStackIsNone[stringValueStackTop - 1] = 1;
            break;
          }
          
          if(entry->type != VAR_STR) {
            DictTypeError(&(*ins), key, name, entry, "not a str");
          }
          
          PushStringValue(entry->string, ins->line);
          stringValueStackIsNone[stringValueStackTop - 1] = 0;
          break;
        }
        
        if(entry->type == VAR_NONE) {
          Push(0);
          lastPushedIsNone = 1;
          break;
        }
        
        if(ins->valueType == VAR_BOOL) {
          if(entry->type == VAR_BOOL) {
            Push(entry->number);
          } else if((entry->type == VAR_INT || entry->type == VAR_FLOAT) && ins->dictOp == 1) {
            Push(entry->number != 0 ? 1 : 0);
          } else {
            DictTypeError(&(*ins), key, name, entry, "not a bool");
          }
          
          lastPushedIsNone = 0;
          break;
        }
        
        if(entry->type != VAR_INT && entry->type != VAR_FLOAT) {
          DictTypeError(&(*ins), key, name, entry, "not a number");
        }
        
        if(ins->valueType == VAR_INT) {
          if(entry->type == VAR_FLOAT && entry->number != floor(entry->number)) {
            printf("%s (%d) : Key \"%s\" of dictionary '%s' holds the float %g, which is not a whole number\n", LocationFile(ins->line), LocationLine(ins->line), key, name, entry->number);
            exit(1);
          }
          
          if(entry->number < -2147483648.0 || entry->number > 2147483647.0) {
            printf("%s (%d) : Key \"%s\" of dictionary '%s' holds %g, which does not fit in an int\n", LocationFile(ins->line), LocationLine(ins->line), key, name, entry->number);
            exit(1);
          }
        }
        
        Push(entry->number);
        lastPushedIsNone = 0;
        break;
      }
      case OP_DICT_IS_NONE: {
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        DictEntry* entry = RequireDictEntry(&(*ins), dict, name, key);
        int isNone = entry->type == VAR_NONE;
        
        Push((ins->dictOp == 0 ? isNone : !isNone) ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_DICT_UPDATE: {
        double amount = Pop();
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        DictEntry* entry = RequireDictEntry(&(*ins), dict, name, key);
        
        if(entry->type != VAR_INT && entry->type != VAR_FLOAT) {
          printf("%s (%d) : Key \"%s\" of dictionary '%s' holds %s, so + and - cannot be used on it\n", LocationFile(ins->line), LocationLine(ins->line), key, name, DictTypeNameWithArticle(entry->type));
          exit(1);
        }
        
        entry->number = (ins->dictOp & 1) == 0 ? entry->number + amount : entry->number - amount;
        
        int amountIsInt = ins->valueType == VAR_INT ||
                          ((ins->dictOp & 2) && amount == floor(amount));
        
        if(entry->type == VAR_INT && !amountIsInt) {
          entry->type = VAR_FLOAT;
        }
        break;
      }
      case OP_DICT_PRINT_VALUE:
      case OP_DICT_FORMAT_ARG: {
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        DictEntry* entry = RequireDictEntry(&(*ins), dict, name, key);
        
        if(ins->opcode == OP_DICT_FORMAT_ARG) {
          if(entry->type == VAR_DICT) {
            DictTypeError(&(*ins), key, name, entry, "which format() cannot use");
          }
          
          PushFormatArg(entry->type, entry->number, 0, entry->type == VAR_STR ? entry->string : NULL);
        } else if(entry->type == VAR_STR) {
          printf("%s\n", entry->string);
        } else if(entry->type == VAR_NONE) {
          printf("NONE\n");
        } else if(entry->type == VAR_BOOL) {
          printf("%s\n", entry->number != 0 ? "true" : "false");
        } else if(entry->type == VAR_DICT) {
          WriteDictText(entry->child);
          printf("\n");
        } else {
          char piece[64];
          
          WriteDictNumber(entry, piece);
          printf("%s\n", piece);
        }
        break;
      }
      case OP_DICT_PRINT_ALL: {
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        
        WriteDictText(dict);
        printf("\n");
        break;
      }
      case OP_DICT_REF_ARG: {
        const char* name;
        int wasOwned = 0;
        if(ins->viaRef && !ins->keepRef && dictRefTop > 0) {
          wasOwned = dictRefStack[dictRefTop - 1].owned;
        }
        Dict* dict = ResolveDict(&(*ins), &name);
        if(wasOwned) {
          /* ownership transferred from popped ref into the arg slot */
          pendingDictFree = NULL;
        }
        
        PushFormatArg(VAR_DICT, 0, 0, NULL);
        {
          FormatArg* slot = &formatArgListStack[formatArgListTop - 1].args[formatArgListStack[formatArgListTop - 1].count - 1];
          slot->dict = dict;
          slot->dictOwned = wasOwned;
        }
        break;
      }
      case OP_DICT_GET_DYN: {
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        DictEntry* entry = RequireDictEntry(&(*ins), dict, name, key);
        
        if(dynStackTop >= MAX_DYN_STACK) {
          printf("%s (%d) : Stack overflow: expression nesting too deep\n", LocationFile(ins->line), LocationLine(ins->line));
          exit(1);
        }
        
        dynStack[dynStackTop].type = entry->type;
        dynStack[dynStackTop].number = entry->number;
        dynStack[dynStackTop].string = entry->type == VAR_STR ? DupString(entry->string) : NULL;
        dynStack[dynStackTop].dict = entry->type == VAR_DICT ? DictClone(entry->child) : NULL;
        dynStackTop++;
        break;
      }
      case OP_DICT_SET_DYN: {
        DynValue value = dynStack[--dynStackTop];
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        
        if(value.type == VAR_STR) {
          DictSetString(dict, key, value.string);
        } else if(value.type == VAR_NONE) {
          DictSetNone(dict, key);
        } else if(value.type == VAR_DICT) {
          SetDictChildOrFail(&(*ins), dict, key, value.dict);
          value.dict = NULL;
        } else {
          DictSetNumber(dict, key, value.type, value.number);
        }
        
        free(value.string);
        DictFree(value.dict);
        break;
      }
      case OP_DICT_CMP: {
        DynValue rhs = dynStack[--dynStackTop];
        DynValue lhs = dynStack[--dynStackTop];
        int result = 0;
        int op = ins->dictOp;
        
        // The kinds of value that can be compared with each other: text,
        // numbers (int and float), bools, NONE
        int lhsKind = lhs.type == VAR_FLOAT ? VAR_INT : lhs.type;
        int rhsKind = rhs.type == VAR_FLOAT ? VAR_INT : rhs.type;
        
        if(lhs.type == VAR_DICT || rhs.type == VAR_DICT) {
          printf("%s (%d) : Dictionaries cannot be compared\n", LocationFile(ins->line), LocationLine(ins->line));
          exit(1);
        }
        
        if(lhsKind == VAR_NONE || rhsKind == VAR_NONE) {
          if(op > 1) {
            printf("%s (%d) : NONE can only be compared with == or !=\n", LocationFile(ins->line), LocationLine(ins->line));
            exit(1);
          }
          
          result = lhsKind == rhsKind;
          
          if(op == 1) {
            result = !result;
          }
        } else if(lhsKind != rhsKind) {
          printf("%s (%d) : Cannot compare %s with %s\n", LocationFile(ins->line), LocationLine(ins->line), DictTypeNameWithArticle(lhs.type), DictTypeNameWithArticle(rhs.type));
          exit(1);
        } else if(lhs.type == VAR_STR) {
          if(op > 1) {
            printf("%s (%d) : Strings can only be compared with == or !=\n", LocationFile(ins->line), LocationLine(ins->line));
            exit(1);
          }
          
          result = strcmp(lhs.string, rhs.string) == 0;
          
          if(op == 1) {
            result = !result;
          }
        } else if(op == 0) {
          result = lhs.number == rhs.number;
        } else if(op == 1) {
          result = lhs.number != rhs.number;
        } else if(op == 2) {
          result = lhs.number > rhs.number;
        } else if(op == 3) {
          result = lhs.number < rhs.number;
        } else if(op == 4) {
          result = lhs.number >= rhs.number;
        } else {
          result = lhs.number <= rhs.number;
        }
        
        free(lhs.string);
        free(rhs.string);
        
        Push(result ? 1 : 0);
        lastPushedIsNone = 0;
        break;
      }
      case OP_DICT_REF_VAR: {
        Variable* v = ResolveVariable(ins->varIndex, ins->isLocal);
        int index = 0;
        
        if(ins->destIsArray) {
          index = CheckBounds(Pop(), v->arraySize, ins->line);
        }
        
        DictRefPush(v->dicts[index], 0, v->name, ins->line);
        break;
      }
      case OP_DICT_REF_CHILD: {
        const char* key = ResolveDictKey(&(*ins));
        const char* parentNameText;
        Dict* parentDict = ResolveDict(&(*ins), &parentNameText);
        char parentName[96];
        
        snprintf(parentName, sizeof(parentName), "%s", parentNameText);
        
        DictEntry* entry = RequireDictEntry(&(*ins), parentDict, parentName, key);
        
        if(entry->type != VAR_DICT) {
          DictTypeError(&(*ins), key, parentName, entry, "not a dictionary");
        }
        
        char childName[512];
        
        snprintf(childName, sizeof(childName), "%s[\"%s\"]", parentName, key);
        
        DictRefPush(entry->child, 0, childName, ins->line);
        break;
      }
      case OP_DICT_SET_COPY: {
        DictRef* sourceRef = DictRefPop();
        Dict* source = sourceRef->dict;
        int sourceOwned = sourceRef->owned;
        
        // The temporary source is moved in below, not freed
        if(sourceOwned) {
          pendingDictFree = NULL;
        }
        
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        
        // The copy is made before the key is replaced: the source can be the
        // entry that is about to be overwritten
        SetDictChildOrFail(&(*ins), dict, key, sourceOwned ? source : DictClone(source));
        break;
      }
      case OP_DICT_LEN_ENTRY: {
        const char* key = ResolveDictKey(&(*ins));
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        DictEntry* entry = RequireDictEntry(&(*ins), dict, name, key);
        
        if(entry->type == VAR_STR) {
          Push((double) strlen(entry->string));
        } else if(entry->type == VAR_DICT) {
          Push((double) entry->child->count);
        } else {
          DictTypeError(&(*ins), key, name, entry, "not a str or a dict, so len() cannot be used on it");
        }
        
        lastPushedIsNone = 0;
        break;
      }
      case OP_DICT_REF_NEW: {
        DictRefPush(DictCreate(), 1, "dictionary", ins->line);
        break;
      }
      case OP_DICT_REF_CLONE: {
        DictRef* top = &dictRefStack[dictRefTop - 1];
        
        if(!top->owned) {
          top->dict = DictClone(top->dict);
          top->owned = 1;
        }
        break;
      }
      case OP_DICT_REF_POP: {
        DictRefPop();
        break;
      }
      case OP_DICT_COPY: {
        DictRef* source = DictRefPop();
        Dict* sourceDict = source->dict;
        int sourceOwned = source->owned;
        
        // The source dictionary is read below, so the free that DictRefPop
        // queued for a temporary one has to wait: take it over here
        if(sourceOwned) {
          pendingDictFree = NULL;
        }
        
        DictRef* dest = DictRefPop();
        
        DictCopyInto(dest->dict, sourceDict);
        
        if(sourceOwned) {
          DictFree(sourceDict);
        }
        break;
      }
      case OP_DICT_CLEAR: {
        const char* name;
        Dict* dict = ResolveDict(&(*ins), &name);
        
        DictClear(dict);
        break;
      }
      case OP_NUM_TO_INT_CHECKED: {
        double value = Pop();
        int wasNone = lastPushedIsNone;
        
        if(!wasNone) {
          if(value != floor(value)) {
            printf("%s (%d) : The value %g is not a whole number, so it cannot be used as an int\n", LocationFile(ins->line), LocationLine(ins->line), value);
            exit(1);
          }
          
          if(value < -2147483648.0 || value > 2147483647.0) {
            printf("%s (%d) : The value %g does not fit in an int\n", LocationFile(ins->line), LocationLine(ins->line), value);
            exit(1);
          }
        }
        
        Push(value);
        lastPushedIsNone = wasNone;
        break;
      }
      case OP_CALL_NATIVE: {
        FormatArgList* list = &formatArgListStack[formatArgListTop - 1];
        const PluginNative* native = PluginNativeAt(ins->nativeIndex);
        
        int argCount = list->count > 0 ? list->count : 1;
        
        VarType* argTypes = malloc((size_t) argCount * sizeof(VarType));
        double* argNumbers = calloc((size_t) argCount, sizeof(double));
        int* argIsNone = calloc((size_t) argCount, sizeof(int));
        char** argStrings = calloc((size_t) argCount, sizeof(char*));
        Dict** argDicts = calloc((size_t) argCount, sizeof(Dict*));
        
        if(argTypes == NULL || argNumbers == NULL || argIsNone == NULL || argStrings == NULL || argDicts == NULL) {
          free(argTypes);
          free(argNumbers);
          free(argIsNone);
          free(argStrings);
          free(argDicts);
          FailOutOfMemory(ins->line);
        }
        
        for(int i = 0; i < list->count; i++) {
          argTypes[i] = list->args[i].type;
          argNumbers[i] = list->args[i].numberValue;
          argIsNone[i] = list->args[i].isNone;
          argStrings[i] = list->args[i].stringValue;
          argDicts[i] = list->args[i].dict;
        }
        
        PluginResult nativeResult;
        char nativeError[1024];
        
        if(!PluginCallNative(ins->nativeIndex, argTypes, argNumbers, argIsNone, argStrings, argDicts, &nativeResult, nativeError, sizeof(nativeError))) {
          fflush(stdout);
          printf("%s (%d) : %s\n", LocationFile(ins->line), LocationLine(ins->line), nativeError);
          free(argTypes);
          free(argNumbers);
          free(argIsNone);
          free(argStrings);
          free(argDicts);
          FreeFormatArgList(list);
          formatArgListTop--;
          exit(1);
        }
        
        free(argTypes);
        free(argNumbers);
        free(argIsNone);
        free(argStrings);
        free(argDicts);
        
        FreeFormatArgList(list);
        formatArgListTop--;
        
        if(native->hasReturn) {
          if(native->returnType == VAR_STR) {
            PushStringValue(nativeResult.string != NULL ? nativeResult.string : "", ins->line);
            stringValueStackIsNone[stringValueStackTop - 1] = nativeResult.isNone;
          } else if(native->returnType == VAR_DICT) {
            DictRefPush(nativeResult.dict != NULL ? nativeResult.dict : DictCreate(), 1, "native result", ins->line);
            nativeResult.dict = NULL;
          } else {
            Push(nativeResult.isNone ? 0 : nativeResult.number);
            lastPushedIsNone = nativeResult.isNone;
          }
        }
        
        free(nativeResult.string);
        DictFree(nativeResult.dict);
        break;
      }
      case OP_SCAN_STRING: {
        int fmtIsNone = 0;
        char* fmt = ResolveStoreSource((*ins), &fmtIsNone);
        
        char* line = ReadLine(stdin);
        int gotLine = line != NULL;
        
        if(gotLine) {
          line[strcspn(line, "\r\n")] = '\0';
        }
        
        int tokenCount = 0;
        char** tokens = TokenizeWhitespace(gotLine ? line : "", &tokenCount);
        
        AssignScannedTokens(tokens, tokenCount, fmtIsNone ? NULL : fmt,
          ins->scanVarIndex, ins->scanVarIsLocal, ins->scanVarCount);
        
        FreeTokens(tokens, tokenCount);
        free(line);
        free(fmt);
        break;
      }
      case OP_SSCANF: {
        int srcIsNone = 0;
        char* src = ResolveStoreSource((*ins), &srcIsNone);
        
        RunSscanf(ins->scanFormat, srcIsNone ? "" : src,
          ins->scanVarIndex, ins->scanVarIsLocal, ins->scanVarCount);
        
        free(src);
        break;
      }
      case OP_SPLIT: {
        int srcIsNone = 0;
        char* src = ResolveStoreSource((*ins), &srcIsNone);
        
        int tokenCount = 0;
        char** tokens = TokenizeWhitespace(srcIsNone ? "" : src, &tokenCount);
        
        AssignSplitTokens(tokens, tokenCount, ins->scanVarIndex, ins->scanVarIsLocal, ins->scanVarCount);
        
        FreeTokens(tokens, tokenCount);
        free(src);
        break;
      }
      case OP_HALT:
        FreeAllVariables();
        return;
    }
  }
  
  FreeAllVariables();
}
