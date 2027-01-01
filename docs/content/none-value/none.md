# The NONE Value

`NONE` represents the absence of a value. It is available for uninitialized or explicitly cleared scalar variables and for individual dictionary entries.

## When a Scalar Variable Is NONE

An `int`, `float`, `bool`, or `str` variable contains `NONE` if it was declared without an initial value, or was explicitly assigned `NONE`.

~~~el
var int score;
// score is NONE

print score;
// prints "NONE"

score = 5;
score = NONE;

print score;
// prints "NONE"
~~~

A `dict` variable is different: declaring it without an initializer creates an empty dictionary (`{}`), not a `NONE` dictionary.

~~~el
var dict profile;

print len(profile);
// prints 0
~~~

## NONE in Dictionary Entries

A dictionary entry can explicitly hold `NONE`. The key still exists, so `has_key()` returns `true` for that key.

~~~el
var dict user = {"name": "Delfin", "nickname": NONE};

if(has_key(user, "nickname")) =
  if(user["nickname"] == NONE) =
    print "No nickname set";
~~~

See [dict](content/dictionaries/dictionary.md) and [Dictionary Functions](content/dictionaries/dictionary-functions.md).

## Printing NONE

Printing a scalar variable or dictionary entry whose value is `NONE` prints the text `NONE`.

## NONE in Math Expressions

If an `int` or `float` variable contains `NONE` and is used in a math expression, it is treated as `0`.

~~~el
var float balance;

var float result = balance + 1;
// balance is treated as 0, so result is 1
~~~

## Comparing Against NONE

An `int`, `float`, `bool`, or `str` variable can be compared against `NONE` using `==` or `!=`. Dictionary entries can also be checked with these operators after the key is accessed.

~~~el
var str nickname;

if(nickname == NONE) =
  print "No nickname yet";

var dict user = {"nickname": NONE};

if(user["nickname"] == NONE) =
  print "No nickname in the dictionary";
~~~

`NONE` comparisons do not support `<`, `>`, `<=`, or `>=`.

## Related

- [Declaring Variables](content/variables/declaring-variables.md)
- [Comparison Operators](content/operators/comparison-operators.md)
- [Arithmetic](content/math/arithmetic.md)
- [dict](content/dictionaries/dictionary.md)
