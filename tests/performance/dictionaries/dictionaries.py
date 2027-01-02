stats = {"count": 0, "total": 0}
for i in range(1, 5001):
    stats["count"] += 1
    stats["total"] += i
print(stats["count"] * 10000 + stats["total"])
