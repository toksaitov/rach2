/* total.c: add up a bill; the C project of the user test. */

#include <stdio.h>

/** Returns the sum of the `n` prices. */
static int total(const int *prices, int n)
{
    int sum = 0;
    int i;

    for (i = 0; i < n; i++) {
        sum += prices[i];
    }
    return sum;
}

/** Prints the bill's total. */
int main(void)
{
    static const int prices[] = {5, 12, 25};

    printf("C: total: %d som\n", total(prices, 3));
    return 0;
}
