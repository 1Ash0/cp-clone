// Segfaults. The worker must report "Killed by signal 11" and carry on.
int main(void)
{
    int *p = 0;
    *p = 1;
    return 0;
}
