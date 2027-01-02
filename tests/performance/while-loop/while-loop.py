i = 0
total = 0
while i < 300_000:
    total += 3
    if total >= 1_000_003:
        total -= 1_000_003
    i += 1
print(total)
