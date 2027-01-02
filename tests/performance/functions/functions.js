function transform(n) {
    return Math.trunc((n * 3 + 7) / 2);
}

let total = 0;
for (let i = 0; i < 10000; i++) {
    total += transform(i);
}
console.log(total);
