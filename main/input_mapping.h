#ifndef INPUT_MAPPING_H
#define INPUT_MAPPING_H

#include <stdint.h>

/*
 * XInput button masks from the 16-bit button field in the USB input report.
 * Change the entries in INPUT_BUTTON_MAPPINGS below to customize the mapping.
 */
#define XINPUT_BUTTON_DPAD_UP       0x0001
#define XINPUT_BUTTON_DPAD_DOWN     0x0002
#define XINPUT_BUTTON_DPAD_LEFT     0x0004
#define XINPUT_BUTTON_DPAD_RIGHT    0x0008
#define XINPUT_BUTTON_START         0x0010
#define XINPUT_BUTTON_BACK          0x0020
#define XINPUT_BUTTON_LEFT_STICK    0x0040
#define XINPUT_BUTTON_RIGHT_STICK   0x0080
#define XINPUT_BUTTON_LEFT_SHOULDER 0x0100
#define XINPUT_BUTTON_RIGHT_SHOULDER 0x0200
#define XINPUT_BUTTON_GUIDE         0x0400
#define XINPUT_BUTTON_A             0x1000
#define XINPUT_BUTTON_B             0x2000
#define XINPUT_BUTTON_X             0x4000
#define XINPUT_BUTTON_Y             0x8000

/* Target bit positions in the 3DS Input Redirection active-low button field. */
typedef enum {
	REDIRECTION_BUTTON_A = 0,
	REDIRECTION_BUTTON_B = 1,
	REDIRECTION_BUTTON_SELECT = 2,
	REDIRECTION_BUTTON_START = 3,
	REDIRECTION_BUTTON_RIGHT = 4,
	REDIRECTION_BUTTON_LEFT = 5,
	REDIRECTION_BUTTON_UP = 6,
	REDIRECTION_BUTTON_DOWN = 7,
	REDIRECTION_BUTTON_R = 8,
	REDIRECTION_BUTTON_L = 9,
	REDIRECTION_BUTTON_X = 10,
	REDIRECTION_BUTTON_Y = 11,
} redirection_button_bit_t;

typedef struct {
	uint16_t xinput_mask;
	uint8_t redirection_bit;
} input_button_mapping_t;

/*
 * Default Xbox-style mapping. A source button can be redirected to another
 * target by changing its redirection bit, or remapped by changing its mask.
 */
static const input_button_mapping_t INPUT_BUTTON_MAPPINGS[] = {
	{XINPUT_BUTTON_A, REDIRECTION_BUTTON_A},
	{XINPUT_BUTTON_B, REDIRECTION_BUTTON_B},
	{XINPUT_BUTTON_BACK, REDIRECTION_BUTTON_SELECT},
	{XINPUT_BUTTON_START, REDIRECTION_BUTTON_START},
	{XINPUT_BUTTON_DPAD_RIGHT, REDIRECTION_BUTTON_RIGHT},
	{XINPUT_BUTTON_DPAD_LEFT, REDIRECTION_BUTTON_LEFT},
	{XINPUT_BUTTON_DPAD_UP, REDIRECTION_BUTTON_UP},
	{XINPUT_BUTTON_DPAD_DOWN, REDIRECTION_BUTTON_DOWN},
	{XINPUT_BUTTON_RIGHT_SHOULDER, REDIRECTION_BUTTON_R},
	{XINPUT_BUTTON_LEFT_SHOULDER, REDIRECTION_BUTTON_L},
	{XINPUT_BUTTON_X, REDIRECTION_BUTTON_X},
	{XINPUT_BUTTON_Y, REDIRECTION_BUTTON_Y},
};

#define INPUT_TRIGGER_THRESHOLD 128
#define REDIRECTION_BUTTON_ZR_BIT 1
#define REDIRECTION_BUTTON_ZL_BIT 2

/* Map the XInput Guide button to the 3DS HOME interface button. */
#define INPUT_HOME_BUTTON_MASK XINPUT_BUTTON_GUIDE
#define REDIRECTION_INTERFACE_HOME_BIT 0

#endif /* INPUT_MAPPING_H */