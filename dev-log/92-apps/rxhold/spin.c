/* spin.c: a CPU-only competitor for run.sh -p: spin until killed. */
int main(void)
{
    volatile unsigned long n = 0;

    for (;;) {
        n++;
    }
}
