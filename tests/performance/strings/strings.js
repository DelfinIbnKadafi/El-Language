const raw = "  El workload  ";
let total = 0;
for (let i = 0; i < 5000; i++) {
    total += raw.trim().toUpperCase().length;
}
console.log(total);
