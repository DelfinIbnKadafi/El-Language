#include <stdio.h>
#include <stdlib.h>

int main(void)
{
    int total = 0;
    char rendered[16];
    for (int i = 0; i < 5000; i++) {
        snprintf(rendered, sizeof(rendered), "%d", i);
        total += atoi(rendered);
    }
    printf("%d\n", total);
    return 0;
}
