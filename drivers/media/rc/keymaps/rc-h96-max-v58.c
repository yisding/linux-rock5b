// SPDX-License-Identifier: GPL-2.0-or-later
// NEC handset supplied with the H96 Max V58.

#include <linux/module.h>
#include <media/rc-map.h>

static struct rc_map_table h96_max_v58[] = {
	{ 0x0100, KEY_MODE },
	{ 0x0101, KEY_NUMERIC_0 },
	{ 0x0104, KEY_NUMERIC_9 },
	{ 0x0105, KEY_NUMERIC_8 },
	{ 0x0108, KEY_NUMERIC_6 },
	{ 0x0109, KEY_NUMERIC_5 },
	{ 0x010c, KEY_NUMERIC_3 },
	{ 0x010d, KEY_NUMERIC_2 },
	{ 0x0110, KEY_VOLUMEDOWN },
	{ 0x0111, KEY_HOME },
	{ 0x0113, KEY_OK },
	{ 0x0116, KEY_UP },
	{ 0x0118, KEY_VOLUMEUP },
	{ 0x0119, KEY_BACK },
	{ 0x011a, KEY_DOWN },
	{ 0x0140, KEY_POWER },
	{ 0x0141, KEY_MUTE },
	{ 0x0142, KEY_BACKSPACE },
	{ 0x0143, KEY_VOICECOMMAND },
	{ 0x0146, KEY_NUMERIC_7 },
	{ 0x014a, KEY_NUMERIC_4 },
	{ 0x014b, KEY_PREVIOUS },
	{ 0x014c, KEY_MENU },
	{ 0x014e, KEY_NUMERIC_1 },
	{ 0x014f, KEY_NEXT },
	{ 0x0150, KEY_RIGHT },
	{ 0x0151, KEY_LEFT },
	{ 0x015a, KEY_PLAYPAUSE },
	{ 0x01f1, KEY_PAGEUP },
	{ 0x01f2, KEY_PAGEDOWN },
};

static struct rc_map_list h96_max_v58_map = {
	.map = {
		.scan = h96_max_v58,
		.size = ARRAY_SIZE(h96_max_v58),
		.rc_proto = RC_PROTO_NEC,
		.name = RC_MAP_H96_MAX_V58,
	},
};

static int __init init_rc_map_h96_max_v58(void)
{
	return rc_map_register(&h96_max_v58_map);
}

static void __exit exit_rc_map_h96_max_v58(void)
{
	rc_map_unregister(&h96_max_v58_map);
}

module_init(init_rc_map_h96_max_v58);
module_exit(exit_rc_map_h96_max_v58);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("H96 Max V58 infrared handset keytable");
