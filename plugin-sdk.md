# El Plugin SDK

This document describes the native plugin ABI used by El Language (`ELApi` version 2).

A plugin is a shared library that adds native functions to El. El loads plugins from a library's `library.json` `plugins` list when the `library "name";` statement is compiled.

## Files

- Public API header: `src/elplugin.h` (this is the only header a plugin needs)
- Host loader/bridge: `src/plugin.c`, `src/plugin.h`

Plugins do not link against `elvm`. El passes an `ELApi` function table to the plugin at load time.

## Supported Plugin Files

Use the platform-native shared library extension:

| Platform | Extension |
|---|---|
| Windows | `.dll` |
| Linux | `.so` |
| macOS | `.dylib` |

`library.json` may list multiple files (for different platforms). El skips entries whose extension is for another platform. An entry with no extension gets the current platform extension added.

Example `library.json`:

```json
{
  "name": "repeat",
  "version": "1.0.0",
  "plugins": ["repeat.dll", "repeat.so", "repeat.dylib"],
  "files": ["helpers.ell"]
}
```

Notes:
- `files` is optional when `plugins` is present (a library can be plugin-only).
- Plugin/file paths must be relative paths inside the library folder (no absolute paths, no `..`).
- If `plugins` is present but no entry matches the current platform, loading fails.

## Exported Entry Points

A plugin exports these C symbols:

```c
EL_EXPORT int  elp_Supports(void);          // required
EL_EXPORT int  elp_Load(const ELApi* api);  // required
EL_EXPORT void elp_Unload(void);            // optional
```

`EL_EXPORT` is defined by `elplugin.h` (`__declspec(dllexport)` on Windows, default visibility on Unix).

### `elp_Supports`

Must return the plugin API version the plugin is built for.

- Current version: `EL_PLUGIN_API_VERSION` (`2`).
- ELVM v2 also accepts v1 plugins (backward compatible), because v2 only appends new fields to the end of `ELApi`.

If it returns an unsupported version, El rejects the plugin with an API version mismatch error.

### `elp_Load`

Called when El loads the plugin (during compilation of the `library` statement, before the library's `.ell` files are pushed).

Use `elp_Load` to store the `api` pointer and register native functions. Return `0` on success. A non-zero return is reported as a plugin load failure.

Do not open connections or allocate long-lived resources unless needed; prefer lazy initialization on first native call.

### `elp_Unload`

Optional. Called when `elvm` exits (including normal exit and runtime/compiler-exit paths where cleanup runs). Use it to close handles/resources owned by the plugin.

## `ELApi` (Version 2)

`elp_Load` receives `const ELApi* api`.

```c
typedef struct ELApi {
  unsigned int size;
  unsigned int version;

  /* v1 (unchanged) */
  int (*Register)(const char* signature, ELNative fn);

  int (*ArgCount)(ELCall* call);
  int (*IsNone)(ELCall* call, int index);

  long long (*GetInt)(ELCall* call, int index);
  double (*GetFloat)(ELCall* call, int index);
  int (*GetBool)(ELCall* call, int index);
  const char* (*GetStr)(ELCall* call, int index);

  void (*ReturnInt)(ELCall* call, long long value);
  void (*ReturnFloat)(ELCall* call, double value);
  void (*ReturnBool)(ELCall* call, int value);
  void (*ReturnStr)(ELCall* call, const char* value);
  void (*ReturnNone)(ELCall* call);

  void (*Error)(ELCall* call, const char* format, ...);

  /* v2 (append-only; check api->size before using) */
  ELType (*ArgType)(ELCall* call, int index);
  ELDict* (*GetDict)(ELCall* call, int index);
  void (*ReturnDict)(ELCall* call, const ELDict* value);

  ELDict* (*DictNew)(void);
  ELDict* (*DictClone)(const ELDict* dict);
  void (*DictFree)(ELDict* dict);

  int (*DictLen)(const ELDict* dict);
  int (*DictHasKey)(const ELDict* dict, const char* key);
  const char* (*DictKeyAt)(const ELDict* dict, int index);
  ELType (*DictGetType)(const ELDict* dict, const char* key);

  long long (*DictGetInt)(const ELDict* dict, const char* key);
  double (*DictGetFloat)(const ELDict* dict, const char* key);
  int (*DictGetBool)(const ELDict* dict, const char* key);
  const char* (*DictGetStr)(const ELDict* dict, const char* key);
  ELDict* (*DictGetDict)(const ELDict* dict, const char* key);

  void (*DictSetInt)(ELDict* dict, const char* key, long long value);
  void (*DictSetFloat)(ELDict* dict, const char* key, double value);
  void (*DictSetBool)(ELDict* dict, const char* key, int value);
  void (*DictSetStr)(ELDict* dict, const char* key, const char* value);
  void (*DictSetNone)(ELDict* dict, const char* key);
  int (*DictSetDict)(ELDict* dict, const char* key, const ELDict* value);

  int (*DictRemove)(ELDict* dict, const char* key);
  void (*DictClear)(ELDict* dict);
} ELApi;
```

Compatibility:
- `version` is the API version (`2`).
- `size` is `sizeof(ELApi)` as provided by the running `elvm`.
- New fields are only added at the end in future versions.
- v1 functions keep the same meaning and position (existing v1 plugins keep working).
- Before calling a v2 field, check that it exists, for example:

```c
#define EL_HAS(api, field) ((api)->size >= offsetof(ELApi, field) + sizeof((api)->field))
```

## Native Function Signature

Register functions with:

```c
api->Register("name(type, type, ...):returntype", fn);
```

Examples:

```c
api->Register("hash_djb2(str):int", native_hash_djb2);
api->Register("repeat_text(str, int):str", native_repeat_text);
api->Register("make_user(str, int):dict", native_make_user);
api->Register("log_write(str)", native_log_write); // no return value
```

Signature rules:
- Function name: letters, digits, `_`, and must not start with a digit.
- Parameter types: `int`, `float`, `bool`, `str`, `dict`.
- Return type: `int`, `float`, `bool`, `str`, `dict`.
- Omit `:returntype` for a function that returns nothing.
- Parameter types are stored dynamically; there is no fixed language-level parameter-count limit. Practical limits depend on available memory and runtime resources.

`Register` returns `1` on success, `0` on invalid signature/invalid registration.

## Native Callback

```c
typedef void (*ELNative)(ELCall* call);
```

`ELCall` is opaque and valid only during the current native call. Do not store it.

## Reading Arguments

Use the getter matching the registered parameter type:

- `api->GetInt(call, i)` -> `long long`
- `api->GetFloat(call, i)` -> `double`
- `api->GetBool(call, i)` -> `0` or `1`
- `api->GetStr(call, i)` -> `const char*` (temporary; valid until the native returns)
- `api->GetDict(call, i)` -> `ELDict*` (borrowed; valid until the native returns)

Other helpers:
- `api->ArgCount(call)` returns the registered argument count.
- `api->IsNone(call, i)` returns `1` if argument `i` is `NONE`.
- `api->ArgType(call, i)` returns an `ELType` tag (`EL_TYPE_INT/FLOAT/BOOL/STR/DICT/NONE`).

`NONE` argument values read as:
- `int`: `0`
- `float`: `0.0`
- `bool`: `0`
- `str`: `""`
- `dict`: `NULL` handle (also reported as `IsNone`)

The El compiler checks argument count/types at call sites. Reading an argument with the wrong getter (type mismatch) is a plugin bug and causes a runtime error.

## Returning Values

Use the return function matching the registered return type:

- `api->ReturnInt(call, value)`
- `api->ReturnFloat(call, value)`
- `api->ReturnBool(call, value)`
- `api->ReturnStr(call, value)` (El copies the string; plugin keeps ownership of its buffer)
- `api->ReturnDict(call, value)` (El copies the dict; plugin keeps ownership of `value`)
- `api->ReturnNone(call)`

Rules:
- If a function has no declared return type, do not return a value.
- If a function has a declared return type but returns nothing, El treats the result as `NONE`.
- Returning a value of the wrong kind is a runtime error.
- `str` return values are copied by El and have no fixed language-level size limit.
- `dict` return values are copied by El (deep copy). The plugin may free its own dict after returning.

### `int` Range (Important)

El `int` is a signed 32-bit value (`-2147483648` to `2147483647`).

`ReturnInt` accepts a `long long` for ABI convenience, but if the function is declared as `:int` and the value is outside the 32-bit range, El stops with a runtime error. For larger integers, return `float` (when appropriate) or return a `str`.

## Dict API (v2)

`ELDict` is an opaque handle to an El dictionary (`dict`).

Ownership/lifetime rules:
- A dict received from `GetDict(...)` is **borrowed**: it belongs to the VM, is only valid during the current native call, and must not be freed by the plugin.
- A dict created with `DictNew()` or `DictClone()` is **owned by the plugin** and must be freed with `DictFree()` when no longer needed.
- `ReturnDict(...)` copies the dict, so the plugin keeps ownership of its original.

Available functions:
- `DictNew()` / `DictClone(dict)` / `DictFree(dict)`
- `DictLen(dict)`, `DictHasKey(dict, key)`, `DictKeyAt(dict, index)`, `DictGetType(dict, key)`
- `DictGetInt/Float/Bool/Str/Dict(dict, key)` (missing key or type mismatch returns `0`/`0.0`/`0`/`""`/`NULL`)
- `DictSetInt/Float/Bool/Str/None/Dict(dict, key, value)` (`DictSetDict` copies `value`, returns `1` on success / `0` on failure such as nesting too deep)
- `DictRemove(dict, key)`, `DictClear(dict)`

`DictKeyAt` returns keys in insertion order (same order as El `print`/`key_at()`).

## Errors

```c
api->Error(call, "message: %s", detail);
```

`Error` reports a runtime error in El (`file (line) : message`) and stops execution. The native should `return;` immediately after calling `Error`.

## Runtime Behavior / Limits

- Plugins are loaded during compilation of `library` statements.
- Native functions are normal global El functions (compiler checks calls).
- Plugin functions run to completion before El continues (no background execution API).
- Arrays are not supported as native arguments or return values.
- `dict` is supported as a native argument/return type (v2).
- No callbacks from plugin code into El functions.
- Plugin names cannot conflict with existing functions/keywords/builtins.
- A plugin file is loaded once per process; repeated library loads do not reload it.

## Minimal Example (v1 style, still valid)

`repeat.c`:

```c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "elplugin.h"

static const ELApi* api;

static void native_repeat_text(ELCall* call) {
  const char* text = api->GetStr(call, 0);
  long long times = api->GetInt(call, 1);

  if(times < 0 || times > 1000) {
    api->Error(call, "repeat_text: times must be 0 to 1000, got %lld", times);
    return;
  }

  size_t len = strlen(text);
  char* out = (char*) malloc(len * (size_t) times + 1);
  if(out == NULL) {
    api->Error(call, "repeat_text: out of memory");
    return;
  }

  out[0] = '\0';
  for(long long i = 0; i < times; i++) {
    strcat(out, text);
  }

  api->ReturnStr(call, out);
  free(out);
}

EL_EXPORT int elp_Supports(void) {
  return EL_PLUGIN_API_VERSION;
}

EL_EXPORT int elp_Load(const ELApi* a) {
  api = a;
  if(!api->Register("repeat_text(str, int):str", native_repeat_text)) {
    return 1;
  }
  return 0;
}
```

Build:

```bash
# Linux
gcc -shared -fPIC -O2 -I path/to/El-Language/src repeat.c -o repeat.so

# Windows (MinGW)
gcc -shared -O2 -I path\to\El-Language\src repeat.c -o repeat.dll

# macOS
gcc -dynamiclib -O2 -I path/to/El-Language/src repeat.c -o repeat.dylib
```

Use from El:

```el
library "repeat";

print repeat_text("ab", 3);
```

## Dict Example (v2)

```c
#include "elplugin.h"

static const ELApi* api;

static void native_make_user(ELCall* call) {
  const char* name = api->GetStr(call, 0);
  long long age = api->GetInt(call, 1);

  ELDict* d = api->DictNew();
  api->DictSetStr(d, "name", name);
  api->DictSetInt(d, "age", age);
  api->DictSetBool(d, "active", 1);

  api->ReturnDict(call, d); /* copied */
  api->DictFree(d);
}

static void native_bump_age(ELCall* call) {
  ELDict* d = api->GetDict(call, 0); /* borrowed */
  if(d == NULL) {
    api->Error(call, "bump_age: dict is NONE");
    return;
  }

  ELDict* out = api->DictClone(d);
  api->DictSetInt(out, "age", api->DictGetInt(out, "age") + 1);
  api->ReturnDict(call, out);
  api->DictFree(out);
}

EL_EXPORT int elp_Supports(void) { return EL_PLUGIN_API_VERSION; }
EL_EXPORT int elp_Load(const ELApi* a) {
  api = a;
  if(!api->Register("make_user(str, int):dict", native_make_user)) return 1;
  if(!api->Register("bump_age(dict):dict", native_bump_age)) return 1;
  return 0;
}
```

El usage:

```el
library "users";

var dict u = make_user("Delfin", 30);
var dict u2 = bump_age(u);
print u["age"];   // 30
print u2["age"];  // 31
```

## Common Load Errors

- Missing exports: plugin must export `elp_Supports` and `elp_Load`
- API version mismatch: plugin built for a newer/unsupported `EL_PLUGIN_API_VERSION`
- No platform-matching plugin in `library.json`
- Plugin not found at expected path
- System loader failure (missing dependency, wrong architecture, etc.)
- Invalid native signature / reserved or duplicate function name

## Security Note

Plugins are native code and run with the same permissions as the `elvm` process. Only install/load plugins from trusted sources.
