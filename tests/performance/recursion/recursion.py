def fibonacci(n):
    if n <= 1:
        return n
    return fibonacci(n - 1) + fibonacci(n - 2)


total = 0
for _ in range(2000):
    total += fibonacci(10)
print(total)
