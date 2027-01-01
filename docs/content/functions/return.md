# Return

`return` sends a value back to whoever called the function. There is no return type to declare — El infers it automatically from the value used in the function's `return` statement(s).

## Syntax

~~~el
function add(var int a, var int b) =
  return a + b;

print add(3, 4);
// prints 7
~~~

## Using a Function Call as a Value

Because a function call produces a value, it can be used directly anywhere a value of the matching type is expected — inside expressions, as an argument, or in another assignment.

~~~el
function is_adult(var int age) =
  return age >= 18;

if(is_adult(20)) =
  print "Allowed";
~~~

## Returning a Dictionary

A function can return a `dict`. The returned dictionary is passed by value, so the caller receives an independent copy.

~~~el
function make_user(var str name, var int age) =
  var dict user = {"name": name, "age": age};
  return user;

var dict account = make_user("Delfin", 21);
print account["name"];
~~~

See [Dictionaries and Functions](content/dictionaries/dictionary.md#dictionaries-and-functions) for dictionary parameter and return rules.

## Bare Return

A `return` with no value simply exits the function early, without producing a value usable by the caller.

~~~el
function check(var int n) =
  if(n < 0) =
    return;
  print n;
~~~

## Behavior

- Every value-returning path in a function must produce a consistent type. Returning `int` and `float` from different return statements is allowed through numeric widening; other types must match the function's inferred return type.
- A function that returns an array must return a compatible array on every possible path — a bare `return;` is not allowed in that case. See [Returning Arrays](content/functions/returning-arrays.md).
- A function that returns a dictionary must return a dictionary on every return path. A bare `return;` or a non-dictionary return value is not valid for a dictionary-returning function.
- Arrays of dictionaries cannot currently be returned from functions.

## Related

- [Functions](content/functions/functions.md)
- [Returning Arrays](content/functions/returning-arrays.md)
- [Recursion](content/functions/recursion.md)
- [dict](content/dictionaries/dictionary.md)
