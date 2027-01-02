#include <stdio.h>

int main(void)
{
    int score = 0;
    for (int i = 0; i < 50000; i++) {
        if (i < 10000) {
            score += 1;
        } else if (i < 30000) {
            score += 2;
        } else {
            score += 3;
        }
    }
    printf("%d\n", score);
    return 0;
}
