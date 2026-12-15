// main.cpp: add up a bill; the C++ project of the user test.

#include <iostream>
#include <vector>

/** Returns the sum of the prices. */
static int total(const std::vector<int> &prices) {
    int sum = 0;

    for (int price : prices) {
        sum += price;
    }
    return sum;
}

/** Prints the bill's total. */
int main() {
    const std::vector<int> prices = {5, 12, 25};

    std::cout << "C++: total: " << total(prices) << " som" << std::endl;
    return 0;
}
