#ifndef MK_WINUSB_H
#define MK_WINUSB_H
#include <stdint.h>

/* Microsoft OS 1.0 for the single fastboot interface. All targets are
 * little-endian. Keep the Android USB interface GUID for native fastboot. */
#define MK_OS_REQUEST 0xcd
static const uint8_t mk_os_string[] = {
	18, 3, 'M',0,'S',0,'F',0,'T',0,'1',0,'0',0,'0',0, MK_OS_REQUEST,0
};
static const uint8_t mk_os_compat[40] = {
	40,0,0,0, 0,1, 4,0, 1,0,0,0,0,0,0,0,
	0,1, 'W','I','N','U','S','B'
};
static const struct __attribute__((packed)) {
	uint32_t length;
	uint16_t version, index, count;
	uint32_t size, type;
	uint16_t name_bytes, name[20];
	uint32_t data_bytes;
	uint16_t guid[39];
} mk_os_property = {
	142, 0x0100, 5, 1, 132, 1,
	40, u"DeviceInterfaceGUID",
	78, u"{F72FE0D4-CBCB-407D-8814-9ED673D0DD6B}"
};
_Static_assert(sizeof(mk_os_property) == 142, "invalid OS property");

/* Return zero for unrelated requests. Both controllers cap at wLength. */
static inline uint16_t mk_os_descriptor(uint8_t type, uint8_t request,
		uint16_t value, uint16_t index, const uint8_t **data)
{
	if (type == 0x80 && request == 6 && value == 0x03ee) {
		*data = mk_os_string;
		return sizeof(mk_os_string);
	}
	if (request != MK_OS_REQUEST || value != 0)
		return 0;
	if (type == 0xc0 && index == 4) {
		*data = mk_os_compat;
		return sizeof(mk_os_compat);
	}
	if ((type == 0xc1 || type == 0xc0) && index == 5) {
		*data = (const uint8_t *)&mk_os_property;
		return sizeof(mk_os_property);
	}
	return 0;
}
#endif
