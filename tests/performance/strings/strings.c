#include <ctype.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    const char raw[] = "  El workload  ";
    int total = 0;
    for (int i = 0; i < 5000; i++) {
        size_t start = 0;
        size_t end = strlen(raw);
        char normalized[sizeof(raw)];
        while (start < end && isspace((unsigned char)raw[start])) {
            start++;
        }
        while (end > start && isspace((unsigned char)raw[end - 1])) {
            end--;
        }
        for (size_t j = start; j < end; j++) {
            normalized[j - start] = (char)toupper((unsigned char)raw[j]);
        }
        normalized[end - start] = '\0';
        total += (int)strlen(normalized);
    }
    printf("%d\n", total);
    return 0;
}
