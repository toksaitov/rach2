// Total.java: add up a bill; the Java 8 project of the user test.

import javax.xml.bind.DatatypeConverter;

/**
 * Prints a bill's total with the version of Java that runs it. It needs Java
 * 8: javax.xml.bind left the JDK in version 11.
 */
public class Total {
    /** Returns the sum of the prices. */
    static int total(int[] prices) {
        int sum = 0;
        for (int price : prices) {
            sum += price;
        }
        return sum;
    }

    public static void main(String[] args) {
        int[] prices = {5, 12, 25};
        int sum = total(prices);
        String hex = DatatypeConverter.printHexBinary(new byte[] {(byte) sum});
        System.out.println("Java " + System.getProperty("java.version") + ": total: " + sum
                + " som, " + hex + " in hexadecimal");
    }
}
