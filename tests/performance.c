#include <stdio.h>

int main(void)
{
    int x = 0;

    for (int i = 0; i < 1000000; i++) {
        x += 7;
        if (x >= 1000003) {
            x -= 1000003;
        }
    }

    printf("%d\n", x);
    return 0;
}
