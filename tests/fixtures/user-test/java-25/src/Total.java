// Total.java: add up a bill; the Java 25 project of the user test.

import java.util.List;

/**
 * Prints a bill's total with the version of Java that runs it. It needs Java
 * 25, whose java.lang.IO and record classes Java 8 does not know.
 */
public class Total {
    /** One line of the bill. */
    record Item(String name, int price) {}

    /** Returns the sum of the prices. */
    static int total(List<Item> bill) {
        int sum = 0;
        for (Item item : bill) {
            sum += item.price();
        }
        return sum;
    }

    public static void main(String[] args) {
        var bill = List.of(new Item("tea", 5), new Item("bread", 12), new Item("plov", 25));
        int sum = total(bill);
        IO.println("Java " + System.getProperty("java.version") + ": total: " + sum + " som");
    }
}
