score = 0
for i in range(50_000):
    if i < 10_000:
        score += 1
    elif i < 30_000:
        score += 2
    else:
        score += 3
print(score)
