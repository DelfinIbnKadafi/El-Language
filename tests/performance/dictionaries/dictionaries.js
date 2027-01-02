const stats = { count: 0, total: 0 };
for (let i = 1; i <= 5000; i++) {
    stats.count++;
    stats.total += i;
}
console.log(stats.count * 10000 + stats.total);
