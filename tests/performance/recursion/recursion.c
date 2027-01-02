#include <stdio.h>

static int fibonacci(int n)
{
    if (n <= 1) {
        return n;
    }
    return fibonacci(n - 1) + fibonacci(n - 2);
}

int main(void)
{
    int total = 0;
    for (int i = 0; i < 2000; i++) {
        total += fibonacci(10);
    }
    printf("%d\n", total);
    return 0;
}
