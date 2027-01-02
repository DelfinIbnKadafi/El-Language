const values = new Array(1000);
for (let i = 0; i < 1000; i++) {
    values[i] = i * 3 + 1;
}
let total = 0;
for (let j = 0; j < 1000; j++) {
    total += values[j];
}
console.log(total);
