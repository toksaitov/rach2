// Program.cs: add up a bill; the C# project of the user test.

using System;

static class Program
{
    /// <summary>Returns the sum of the prices.</summary>
    static int Total(int[] prices)
    {
        int sum = 0;
        foreach (int price in prices)
        {
            sum += price;
        }
        return sum;
    }

    /// <summary>Prints the bill's total.</summary>
    static void Main()
    {
        int[] prices = { 5, 12, 25 };
        Console.WriteLine($"C#: total: {Total(prices)} som");
    }
}
