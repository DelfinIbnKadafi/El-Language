raw = "  El workload  "
total = 0
for _ in range(5000):
    total += len(raw.strip().upper())
print(total)
