let i = 0;
let total = 0;
while (i < 300000) {
    total += 3;
    if (total >= 1000003) {
        total -= 1000003;
    }
    i++;
}
console.log(total);
