#include <stdio.h>

int main(void)
{
    int i = 0;
    int total = 0;
    while (i < 300000) {
        total += 3;
        if (total >= 1000003) {
            total -= 1000003;
        }
        i++;
    }
    printf("%d\n", total);
    return 0;
}
