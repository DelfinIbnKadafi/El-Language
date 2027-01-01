// Regression coverage for array parameters.
// Expected behavior: list literals, scalar broadcasts, and existing arrays
// preserve every element for int, float, bool, and str parameters.

function show_int(var int values[3]) =
  print values[0];
  print values[1];
  print values[2];

function show_float(var float values[3]) =
  print values[0];
  print values[1];
  print values[2];

function show_bool(var bool values[3]) =
  print values[0];
  print values[1];
  print values[2];

function show_str(var str values[3]) =
  print values[0];
  print values[1];
  print values[2];

print "int literal";
show_int([1, 2, 3]);
print "int broadcast";
show_int(7);
print "int existing array";
var int existing_int[3] = {4, 5, 6};
show_int(existing_int);

print "float literal";
show_float([1.5, 2.5, 3.5]);
print "float broadcast";
show_float(2.5);
print "float existing array";
var float existing_float[3] = {4.5, 5.5, 6.5};
show_float(existing_float);

print "bool literal";
show_bool([true, false, true]);
print "bool broadcast";
show_bool(true);
print "bool existing array";
var bool existing_bool[3] = {false, true, false};
show_bool(existing_bool);

print "str literal";
show_str(["one", "two", "three"]);
print "str broadcast";
show_str("repeat");
print "str existing array";
var str existing_str[3] = {"alpha", "beta", "gamma"};
show_str(existing_str);
