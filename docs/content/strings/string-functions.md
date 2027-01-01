# String Functions

## len()

Returns the byte length of a `str`, the size of an array, or the number of keys in a dictionary.

~~~el
var str[16] name = "Delfin";
print len(name);
// prints 6

var int numbers[5];
print len(numbers);
// prints 5

var dict profile = {"name": "Delfin", "active": true};
print len(profile);
// prints 2
~~~

### Behavior

- On an array (of any supported element type, including `dict`) referenced by name **without** an index, `len()` gives the array's declared size.
- On a string value — a literal, a `str` variable, an indexed element of a `str` array, or another string-producing expression — `len()` measures the string's current byte length at runtime.
- On a dictionary, `len()` gives its number of keys. For an array of dictionaries, `len(users)` gives the array size, while `len(users[0])` gives the number of keys in the first dictionary.
- `len()` of a [`NONE`](content/none-value/none.md) string is `NONE`.

~~~el
var str names[3] = {"Alice", "Bob", "Charlie"};
var dict users[2];

users[0]["name"] = "Alice";

print len(names);
// prints 3 (array size)

print len(names[0]);
// prints 5 (length of "Alice")

print len(users);
// prints 2 (array size)

print len(users[0]);
// prints 1 (number of keys in the first dictionary)
~~~

## upper() / lower()

Return a copy of a `str` with every letter converted to uppercase or lowercase.

~~~el
print upper("hello");
// prints "HELLO"

print lower("WORLD");
// prints "world"
~~~

`upper()` and `lower()` of a `NONE` string return `NONE`.

## trim()

Returns a copy of a `str` with leading and trailing whitespace removed.

~~~el
var str[16] padded = "  spaced  ";
print trim(padded);
// prints "spaced"
~~~

`trim()` of a `NONE` string returns `NONE`.

## Related

- [str](content/data-types/str.md)
- [Sized Strings](content/strings/sized-strings.md)
- [Arrays](content/arrays/arrays.md)
- [dict](content/dictionaries/dictionary.md)
- [Dictionary Functions](content/dictionaries/dictionary-functions.md)
- [format()](content/strings/format.md)
