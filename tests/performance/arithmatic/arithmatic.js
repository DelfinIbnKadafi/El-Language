let total = 0;
for (let i = 1; i <= 20000; i++) {
    total += Math.trunc((i * 13 + 19) / 7);
}
console.log(total);
