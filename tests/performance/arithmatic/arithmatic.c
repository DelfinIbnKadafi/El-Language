#include <stdio.h>

int main(void)
{
    int total = 0;
    for (int i = 1; i <= 20000; i++) {
        total += (i * 13 + 19) / 7;
    }
    printf("%d\n", total);
    return 0;
}
