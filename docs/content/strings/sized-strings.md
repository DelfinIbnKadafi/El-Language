# Sized Strings

Every `str` variable has a maximum number of bytes it can hold. EL calls this a sized string. The size is measured in bytes, not Unicode code points; a multi-byte UTF-8 character can use more than one byte.

## Declaration

```el
var str[size] name;
```

Example:

```el
var str[5] username;
```

## Default Size

If you don't specify a size, the default maximum is 255 bytes.

```el
var str name;
// same as: var str[255] name;
```

## Truncation

If an assigned string exceeds the declared size, EL automatically truncates the value — it does not crash or raise an error.

```el
var str[5] text;

text = "HelloWorld";
print text;
// prints "Hello"
```

Extra bytes are simply removed, and the program continues running normally.

## Related

- [str](content/data-types/str.md)
- [String Comparison](content/strings/string-comparison.md)
- [input](content/console/input.md)
