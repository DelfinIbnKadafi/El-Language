#include <stdio.h>

int main(void)
{
    int values[1000];
    int total = 0;
    for (int i = 0; i < 1000; i++) {
        values[i] = i * 3 + 1;
    }
    for (int j = 0; j < 1000; j++) {
        total += values[j];
    }
    printf("%d\n", total);
    return 0;
}
