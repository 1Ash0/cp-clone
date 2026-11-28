// Burns CPU forever. Must be stopped by the time limit.
int main(void)
{
    volatile unsigned long n = 0;
    for (;;)
        n++;
}
