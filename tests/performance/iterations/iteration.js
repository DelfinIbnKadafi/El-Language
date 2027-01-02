let x = 0;
for (let i = 0; i < 1_000_000; i++) {
    x += 7;
    if (x >= 1_000_003) {
        x -= 1_000_003;
    }
}
console.log(x);
