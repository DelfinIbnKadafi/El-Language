function fibonacci(n) {
    if (n <= 1) {
        return n;
    }
    return fibonacci(n - 1) + fibonacci(n - 2);
}

let total = 0;
for (let i = 0; i < 2000; i++) {
    total += fibonacci(10);
}
console.log(total);
