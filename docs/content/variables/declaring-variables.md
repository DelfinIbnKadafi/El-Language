# Declaring Variables

A variable is declared with the `var` keyword, followed by a data type and a name.

## Syntax

~~~el
var data_type name;
var data_type name = value;
~~~

## Supported Data Types

El supports five declared data types:

- [int](content/data-types/int.md) — whole numbers.
- [float](content/data-types/float.md) — decimal numbers.
- [bool](content/data-types/bool.md) — `true` or `false`.
- [str](content/data-types/str.md) — text, with a configurable maximum length.
- [dict](content/dictionaries/dictionary.md) — string-keyed collections of values, including nested dictionaries.

## Examples

~~~el
var int age = 21;
var bool isOnline = true;
var float price = 19.99;
var str[16] name = "Delfin";
var dict user = {"name": "Delfin", "age": 21};
~~~

## Behavior

- A variable can be declared with or without an initial value.
- An uninitialized `int`, `float`, `bool`, or `str` variable contains [`NONE`](content/none-value/none.md) until assigned a value.
- A `dict` variable is initialized as an empty dictionary when declared without an initializer. Its entries can individually contain `NONE`.
- `str` variables can optionally declare a fixed maximum length using `str[size]`. See [Sized Strings](content/strings/sized-strings.md).
- A variable can be declared as an array by adding `[size]` after its name, e.g. `var int numbers[5];`. Arrays of dictionaries use the same declaration shape, e.g. `var dict users[5];`; see [Arrays](content/arrays/arrays.md) and [dict](content/dictionaries/dictionary.md).

## Common Mistakes

Declaring a variable with a name that's already visible in the current or an enclosing scope is a compile-time error, even if the earlier declaration is in a different block:

~~~el
var int score = 10;

if(true) =
  var int score = 20;
  // error: Variable 'score' already declared
~~~

See [Scope: Global & Local](content/variables/scope.md) for details.

## Related

- [Assignment & Updates](content/variables/assignment-and-updates.md)
- [The NONE Value](content/none-value/none.md)
- [Arrays](content/arrays/arrays.md)
- [dict](content/dictionaries/dictionary.md)
