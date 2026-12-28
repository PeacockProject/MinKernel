/* cc -std=c11 tools/test-winusb.c -o test-winusb && ./test-winusb */
#include "../stage0/common/mk_winusb.h"
#include <assert.h>
#include <string.h>

int main(void)
{
	const uint8_t *data = 0;
	assert(mk_os_descriptor(0x80, 6, 0x03ee, 0, &data) == 18);
	assert(!memcmp(data + 2, u"MSFT100", 14));
	uint8_t vendor = data[16];
	assert(mk_os_descriptor(0xc0, vendor, 0, 4, &data) == 40);
	assert(data[0] == 40 && data[8] == 1 && data[16] == 0);
	assert(!memcmp(data + 18, "WINUSB\0", 8));
	assert(mk_os_descriptor(0xc1, vendor, 0, 5, &data) == 142);
	assert(data[0] == 142 && data[10] == 132 && data[14] == 1);
	assert(data[18] == 40 && !memcmp(data + 20, u"DeviceInterfaceGUID", 40));
	assert(data[60] == 78 && !memcmp(data + 64,
		u"{F72FE0D4-CBCB-407D-8814-9ED673D0DD6B}", 78));
	assert(!mk_os_descriptor(0xc1, vendor, 1, 5, &data));
	assert(!mk_os_descriptor(0x40, vendor, 0, 4, &data));
	assert(!mk_os_descriptor(0x80, 6, 0x0301, 0, &data));
}
