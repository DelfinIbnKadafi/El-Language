# Arrays

El supports arrays of `int`, `float`, `bool`, and `str`. It also supports arrays of `dict`, which use dictionary-key access after the array index; see [Arrays of Dictionaries](content/dictionaries/dictionary.md#arrays-of-dictionaries).

## Declaration

For scalar element types:

~~~el
var data_type name[size];
~~~

Examples:

~~~el
var int numbers[5];
var str names[10];
var bool status[3];
var float prices[4];
~~~

For dictionaries:

~~~el
var dict users[3];
~~~

## Indexing

Array indexing is zero-based: it starts at `0` and ends at `size - 1`.

~~~el
numbers[0] = 10;
numbers[4] = 50;
~~~

An array of dictionaries is indexed first by its element number and then by a string key:

~~~el
var dict users[2];

users[0]["name"] = "Alice";
users[1]["name"] = "Bob";

print users[0]["name"];
~~~

## Usage

A scalar array variable must be accessed using an index when reading or writing an element. Reading or writing a scalar array as a whole is not supported outside the documented function parameter/return operations.

~~~el
print numbers[0];
~~~

Invalid example:

~~~el
print numbers;
// error: Variable 'numbers' is an array and must be indexed
~~~

Use `len(array)` to get its declared size. See [String Functions](content/strings/string-functions.md).

## Array Size

Array size is declared explicitly and is fixed for that variable. Storage is allocated dynamically by ELVM, so practical size is limited by available memory.

## Related

- [Initial Values](content/arrays/initial-values.md)
- [Copying Values](content/arrays/copying-values.md)
- [Sized Strings](content/strings/sized-strings.md)
- [Array Parameters](content/functions/array-parameters.md)
- [Returning Arrays](content/functions/returning-arrays.md)
- [Arrays of Dictionaries](content/dictionaries/dictionary.md#arrays-of-dictionaries)
