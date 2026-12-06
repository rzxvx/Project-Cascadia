/* the iPad's ld cannot bind lazy stubs, so the one libgcc helper mtlog needs lives here */
unsigned int __udivsi3(unsigned int n, unsigned int d)
{
    unsigned int q = 0, r = 0;
    int i;

    for(i = 31; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1);
        if(r >= d) {
            r -= d;
            q |= 1u << i;
        }
    }
    return q;
}
