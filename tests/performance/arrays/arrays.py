values = [0] * 1000
for i in range(1000):
    values[i] = i * 3 + 1
total = 0
for value in values:
    total += value
print(total)
