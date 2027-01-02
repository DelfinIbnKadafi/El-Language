#include <stdio.h>

static int transform(int n)
{
    return (n * 3 + 7) / 2;
}

int main(void)
{
    int total = 0;
    for (int i = 0; i < 10000; i++) {
        total += transform(i);
    }
    printf("%d\n", total);
    return 0;
}
