def transform(n):
    return (n * 3 + 7) // 2


total = 0
for i in range(10_000):
    total += transform(i)
print(total)
