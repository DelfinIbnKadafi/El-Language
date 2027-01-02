#include <stdio.h>

int main(void)
{
    int count = 0;
    int total = 0;
    for (int i = 1; i <= 5000; i++) {
        count++;
        total += i;
    }
    printf("%d\n", count * 10000 + total);
    return 0;
}
