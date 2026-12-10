// Host check: cc test/test_hidparse.c -o /tmp/t && /tmp/t
#include <assert.h>
#include <stdio.h>
#include "../main/hidparse.h"
int main(void) {
    const uint8_t d[] = {
        0x05,0x84, 0x09,0x04, 0xA1,0x01,
        0x85,0x0C, 0x05,0x85, 0x09,0x66, 0x15,0x00, 0x25,0x64, 0x75,0x08, 0x95,0x01, 0xB1,0xA2, // charge% id 0x0C
        0x85,0x0D, 0x09,0x68, 0x75,0x10, 0x95,0x01, 0xB1,0xA2,                                   // runtime id 0x0D
        0x85,0x16, 0x09,0x4B, 0x09,0x42, 0x09,0xD0, 0x09,0x45, 0x75,0x01, 0x95,0x04, 0xB1,0xA2,  // 4 bits: NeedRepl(ignored),Below,AC,Disch
        0x75,0x04, 0x95,0x01, 0xB1,0x03,                                                          // padding
        0xC0 };
    hfld_t f[8]; int n = hid_parse(d, sizeof d, f, 8);
    assert(n == 5);
    assert(f[0].usage == 0x66 && f[0].id == 0x0C && f[0].type == 3 && f[0].off == 0 && f[0].size == 8);
    assert(f[1].usage == 0x68 && f[1].id == 0x0D && f[1].size == 16);
    assert(f[2].usage == 0x42 && f[2].id == 0x16 && f[2].off == 1);
    assert(f[3].usage == 0xD0 && f[3].off == 2);
    assert(f[4].usage == 0x45 && f[4].off == 3);
    uint8_t rep[] = {0b00000101}; uint32_t v;      // bit0=NeedRepl bit1=below bit2=AC bit3=disch
    assert(hbits(rep, 1, f[3].off, 1, &v) && v == 1);
    assert(hbits(rep, 1, f[2].off, 1, &v) && v == 0);
    uint8_t rt[] = {0x34, 0x12}; assert(hbits(rt, 2, 0, 16, &v) && v == 0x1234);
    assert(!hbits(rt, 1, 0, 16, &v));
    puts("ok");
    return 0;
}
