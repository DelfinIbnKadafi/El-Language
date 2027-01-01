# Parameters

A function can receive values through parameters. Every parameter is declared with `var`, just like a normal variable.

## Syntax

~~~el
function function_name(var int count, var float price, var str[16] label, var bool enabled, var dict options) =
  // code
~~~

Scalar parameters support all five El data types: `int`, `float`, `str`, `bool`, and `dict`. Strings can declare a maximum length in the parameter declaration. Arrays of the four scalar element types can also be passed as array parameters; see [Array Parameters](content/functions/array-parameters.md).

## Example

~~~el
function greet(var str[16] name) =
  print format("Hello, %s!", name);

function describe(var dict user) =
  print user["name"];
  print user["active"];

var dict account = {"name": "Delfin", "active": true};

greet("Delfin");
describe(account);
~~~

## Behavior

- Parameters follow the same local-scope rules as any other local variable — see [Scope: Global & Local](content/variables/scope.md).
- A parameter's name cannot reuse a name already visible from an outer scope (no shadowing).
- Calling a function with too few or too many arguments is a compile-time error.
- Passing a `float` value for a parameter declared as `int` is a compile-time error.
- Dictionary parameters are passed by value. The function receives an independent copy; changing that parameter does not change the caller's dictionary. See [dict](content/dictionaries/dictionary.md#dictionaries-and-functions).
- Arrays can also be used as parameters — see [Array Parameters](content/functions/array-parameters.md). Arrays of dictionaries are not supported as function parameters.

## Related

- [Functions](content/functions/functions.md)
- [Array Parameters](content/functions/array-parameters.md)
- [Return](content/functions/return.md)
- [dict](content/dictionaries/dictionary.md)
