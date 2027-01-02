#ifndef ELPLUGIN_H
#define ELPLUGIN_H

// EL plugin API, version 2.
//
// A plugin is a shared library (.dll on Windows, .so on Linux, .dylib on
// macOS) that adds native functions to EL. This is the only file a plugin
// needs: it does not link against elvm, everything goes through the ELApi
// table that elvm hands to elp_Load().
//
// A plugin exports these C functions:
//
//   int  elp_Supports(void);            required, return EL_PLUGIN_API_VERSION
//   int  elp_Load(const ELApi* api);    required, register natives, 0 = ok
//   void elp_Unload(void);              optional, called when elvm exits
//
// Any language that can export C functions can be used (C, C++, Rust, Go,
// Zig, ...).

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
#define EL_EXPORT __declspec(dllexport)
#else
#define EL_EXPORT __attribute__((visibility("default")))
#endif

#define EL_PLUGIN_API_VERSION 2

// One running call of a native function. Only valid inside that call.
typedef struct ELCall ELCall;

// Opaque dictionary handle (EL 'dict'). A handle received as an argument is
// borrowed and only valid during the current native call. Dicts created with
// api->DictNew() / DictClone() are owned by the plugin and must be freed with
// api->DictFree() when no longer needed.
typedef struct ELDict ELDict;

// Value type tag used by the v2 dict API.
typedef enum {
  EL_TYPE_NONE = 0,
  EL_TYPE_INT = 1,
  EL_TYPE_FLOAT = 2,
  EL_TYPE_BOOL = 3,
  EL_TYPE_STR = 4,
  EL_TYPE_DICT = 5
} ELType;

// A native function. Read the arguments with the Get* functions and give the
// result with one Return* function.
typedef void (*ELNative)(ELCall* call);

// Table of functions elvm gives to the plugin. 'size' is the size of the
// table as elvm knows it, so a newer plugin can check a field exists before
// using it. New fields are only ever added at the end.
typedef struct ELApi {
  unsigned int size;
  unsigned int version;
  
  // Register a native function. 'signature' is written like this:
  //   "name(type, type, ...):returntype"
  // where each type is int, float, bool, str or dict, and ":returntype" is
  // left out for a function that returns nothing. Examples:
  //   "hash_djb2(str):int"
  //   "mysql_connect(str, str, str, str, int):int"
  //   "make_user(str, int):dict"
  //   "log_write(str)"
  // Returns 1 on success, 0 if the signature is not valid.
  int (*Register)(const char* signature, ELNative fn);
  
  // Number of arguments of this call (always the registered count)
  int (*ArgCount)(ELCall* call);
  
  // 1 if argument 'index' (counted from 0) is NONE
  int (*IsNone)(ELCall* call, int index);
  
  // Read argument 'index'. A NONE argument reads as 0, 0.0, 0 or "".
  // The pointer from GetStr is only valid until the native returns, copy it
  // if the plugin needs to keep it.
  long long (*GetInt)(ELCall* call, int index);
  double (*GetFloat)(ELCall* call, int index);
  int (*GetBool)(ELCall* call, int index);
  const char* (*GetStr)(ELCall* call, int index);
  
  // Give the result of the call. ReturnStr copies the text, so the plugin
  // keeps ownership of its own memory. An EL int is a 32 bit number: if a
  // function declared ":int" gives a value outside -2147483648..2147483647,
  // the program stops with a runtime error instead of using a wrong number.
  // Return such a value as a float or a str instead.
  void (*ReturnInt)(ELCall* call, long long value);
  void (*ReturnFloat)(ELCall* call, double value);
  void (*ReturnBool)(ELCall* call, int value);
  void (*ReturnStr)(ELCall* call, const char* value);
  void (*ReturnNone)(ELCall* call);
  
  // Stop the program with a runtime error "file (line) : message". The native
  // should return right after calling it.
  void (*Error)(ELCall* call, const char* format, ...);

  // --- v2 (append-only; check api->size before using) ---

  // Type of argument 'index' (EL_TYPE_*).
  ELType (*ArgType)(ELCall* call, int index);

  // Borrowed dict handle for a dict argument. Only valid during this call.
  // Returns NULL if the argument is not a dict.
  ELDict* (*GetDict)(ELCall* call, int index);

  // Return a dict result. The value is copied, so the plugin keeps ownership
  // of 'value' (and may free it).
  void (*ReturnDict)(ELCall* call, const ELDict* value);

  // Create a new empty dict (owned by the plugin; free with DictFree).
  ELDict* (*DictNew)(void);

  // Deep-copy a dict (owned by the plugin; free with DictFree).
  ELDict* (*DictClone)(const ELDict* dict);

  // Free a dict created by DictNew/DictClone. NULL is safe.
  void (*DictFree)(ELDict* dict);

  // Number of keys in 'dict'.
  int (*DictLen)(const ELDict* dict);

  // 1 if 'key' exists in 'dict', 0 otherwise.
  int (*DictHasKey)(const ELDict* dict, const char* key);

  // Key at position 'index' (0-based, insertion order), or "" if out of range.
  const char* (*DictKeyAt)(const ELDict* dict, int index);

  // Type of value stored at 'key' (EL_TYPE_*), or EL_TYPE_NONE if missing.
  ELType (*DictGetType)(const ELDict* dict, const char* key);

  // Read value at 'key'. Missing keys / type mismatches return 0/0.0/"".
  // Returned strings/dicts are borrowed from 'dict' and remain valid until
  // 'dict' is modified or freed.
  long long (*DictGetInt)(const ELDict* dict, const char* key);
  double (*DictGetFloat)(const ELDict* dict, const char* key);
  int (*DictGetBool)(const ELDict* dict, const char* key);
  const char* (*DictGetStr)(const ELDict* dict, const char* key);
  ELDict* (*DictGetDict)(const ELDict* dict, const char* key);

  // Set value at 'key' (creates or replaces). For DictSetDict, 'value' is
  // copied (plugin keeps ownership of 'value'). Returns 1 on success, 0 on
  // failure (e.g. nesting too deep).
  void (*DictSetInt)(ELDict* dict, const char* key, long long value);
  void (*DictSetFloat)(ELDict* dict, const char* key, double value);
  void (*DictSetBool)(ELDict* dict, const char* key, int value);
  void (*DictSetStr)(ELDict* dict, const char* key, const char* value);
  void (*DictSetNone)(ELDict* dict, const char* key);
  int (*DictSetDict)(ELDict* dict, const char* key, const ELDict* value);

  // Remove 'key'. Returns 1 if removed, 0 if it did not exist.
  int (*DictRemove)(ELDict* dict, const char* key);

  // Remove all keys.
  void (*DictClear)(ELDict* dict);
} ELApi;

#ifdef __cplusplus
}
#endif

#endif
