# Type Conversion

`int()`, `float()`, and `str()` convert supported scalar values from one data type to another. They also accept dictionary entries whose runtime values can be converted. A whole dictionary is not a scalar conversion input.

## int()

Converts a `str`, `float`, or `bool` value to `int`.

~~~el
var str[8] age_text = "42";
var int age = int(age_text);

print age;
// prints 42
~~~

- From `str`: the text must be a valid number, or the result is [`NONE`](content/none-value/none.md).
- From `float`: the decimal part is truncated (dropped, not rounded).
- From `bool`: `true` becomes `1`, `false` becomes `0`.
- From `NONE`: the result is `NONE`.

~~~el
print int("3.99");
// prints 3 (parsed, then truncated)

print int("abc");
// prints NONE (not a valid number)
~~~

## float()

Converts a `str`, `int`, or `bool` value to `float`. The decimal part is kept.

~~~el
var str[8] price_text = "19.99";
var float price = float(price_text);

print price;
// prints 19.99

print float("abc");
// prints NONE
~~~

## str()

Converts an `int`, `float`, or `bool` value to `str`, using the same formatting as `print` (floats without trailing zeros, booleans as `true` / `false`). A `str` argument is returned unchanged. [`NONE`](content/none-value/none.md) becomes the text `"NONE"`.

~~~el
print str(42);
// prints "42"

print str(3.14);
// prints "3.14"

print str(true);
// prints "true"
~~~

## Behavior

- Each conversion accepts one supported scalar value: a literal, variable, indexed array element, function/built-in call, or compatible dictionary entry.
- The result can be assigned to a variable, passed as a function argument, used in `print` or `format()`, or returned from a function.
- A dictionary entry is checked according to the value it actually holds at runtime.

~~~el
var dict item = {"price": "19.99"};
var float price = float(item["price"]);
var str combined = format("Price: %s", str(price));

print combined;
// prints "Price: 19.99"
~~~

## Related

- [int](content/data-types/int.md)
- [float](content/data-types/float.md)
- [str](content/data-types/str.md)
- [dict](content/dictionaries/dictionary.md)
- [format()](content/strings/format.md)
