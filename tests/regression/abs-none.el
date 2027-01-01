// Regression coverage for abs(NONE).
var float missing;

print abs(missing); // Expected: 0

var float result = abs(missing);
print result;       // Expected: 0

print abs(-12);     // Expected: 12
print abs(0);       // Expected: 0
print abs(3.5);     // Expected: 3.5
