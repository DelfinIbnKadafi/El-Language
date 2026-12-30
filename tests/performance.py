x = 0
for _ in range(1_000_000):
    x += 7
    if x >= 1_000_003:
        x -= 1_000_003
print(x)
