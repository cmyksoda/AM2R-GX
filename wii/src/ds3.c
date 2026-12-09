#include "ds3.h"
#include "hooks.h"
#include "log.h"

#include <gccore.h>
#include <ogc/ipc.h>
#include <ogc/usb.h>
#include <string.h>
#include <unistd.h>
#include <wiiuse/wpad.h>

#define SONY_VID 0x054c
#define DS3_PID 0x0268
#define DS4_PID 0x05c4
#define DS4V2_PID 0x09cc
#define DS5_PID 0x0ce6
#define DS5_EDGE_PID 0x0df2
#define MS_VID 0x045e
#define SIDEWINDER_PID 0x0007 /* SideWinder Game Pad USB */
#define SIDEWINDER_BYTES 4
#define SIDEWINDER_LOG_REPORTS 32 /* changed reports logged per connection, so a tester's log shows the layout */
#define DS3_IN_ENDPOINT 0x81
#define DS4_IN_ENDPOINT 0x84
#define DS4_OUT_ENDPOINT 0x03
#define DS4_REPORT_BYTES 64
#define DS4_OUT_BYTES 32
#define DS5_OUT_BYTES 63
#define REPORT_BYTES 49
#define WAKE_BYTES 17
#define HOST_BYTES 8
#define LED_BYTES 35
#define SCAN_FRAMES 120
#define STUCK_FRAMES 120
#define MAX_DEVICES 8
/* libogc's heap charges every block a 32-byte page and an 8-byte header on top of its size, and keeps 8 bytes */
#define IPC_BLOCK(n) ((((n) + 31) & ~31u) + 32 + 8)

/* IOS reads and writes these directly: 32-byte aligned, and in MEM2 (a Wii U's IOS refuses MEM1 buffers). */
typedef struct {
	u8 report[64];
	u8 wake[32];
	u8 leds[64];
} Ds3Buffers;

/* DS3 output report 0x01 as libsicksaxis and embedded-game-controller send it over USB on a Wii: rumble in bytes 1-4
 * (right duration, right on/off, left duration, left force), LED 1 lit in byte 9, then the four LED timings. */
static const u8 led_report[LED_BYTES] = {
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
	0xff, 0x27, 0x10, 0x00, 0x32, 0xff, 0x27, 0x10, 0x00, 0x32,
	0xff, 0x27, 0x10, 0x00, 0x32, 0xff, 0x27, 0x10, 0x00, 0x32,
	0x00, 0x00, 0x00, 0x00, 0x00,
};

/* Feature report 0xF4 as a PS3 sends it on USB: start reporting */
static const u8 operational[] = { 0x42, 0x0c, 0x00, 0x00 };

static s32 heap = -1;
static Ds3Buffers *buf;
static s32 fd = -1;
static volatile bool busy;
static volatile s32 result;
static volatile u32 generation; /* a late answer to a request from before close_pad() is dropped */
static int scan_wait;
static int waited;
static bool ready, shown;
static bool lit; /* the LED/light bar report has gone out for this connection */
static Ds3Pad last;
/* A DS4 or DualSense streams reports on its own and shares endpoints; only a DS3 needs waking */
static enum { PAD_DS3, PAD_DS4, PAD_DS5, PAD_SIDEWINDER } kind;
static u8 sw_endpoint;
static u16 sw_bytes;
static int sw_logged;
static bool edge; /* a DualSense Edge takes only the newer rumble mode */
static u8 rumble_want, rumble_sent; /* big motor force; the small one runs at full when it is past half */
static volatile bool sending; /* the transfer in flight is a rumble report, not a read */
static const char *pad_name = "DS3";

static s32 on_report(s32 res, void *data)
{
	if ((u32)data != generation)
		return 0;
	result = res;
	busy = false;
	return 0;
}

static bool buffers(void)
{
	if (buf)
		return true;
	if (heap < 0)
		heap = iosCreateHeap((IPC_BLOCK(sizeof(Ds3Buffers)) + 8 + 31) & ~31u);
	if (heap >= 0)
		buf = iosAlloc(heap, sizeof(Ds3Buffers));
	return buf != NULL;
}

/* Rumble and LEDs share the output report; one transfer at a time goes to the pad, so a change waits for the read. */
static s32 send_rumble(bool async)
{
	u8 level = rumble_want, small = level > 0x80 ? 0xff : 0;

	if (kind == PAD_DS5) {
		memset(buf->leds, 0, DS5_OUT_BYTES);
		buf->leds[0] = 0x02;
		buf->leds[1] = edge ? 0x02 : 0x03; /* the Edge has no legacy vibration; it takes flag 0x04 at [39] */
		buf->leds[2] = 0x14; /* light bar and player LEDs */
		buf->leds[3] = small;
		buf->leds[4] = level;
		buf->leds[39] = edge ? 0x04 : 0;
		buf->leds[44] = 0x04; /* the middle player LED: player 1 */
		buf->leds[47] = 0x40; /* light bar blue, as on the DS4 */
		return async ? USB_WriteIntrMsgAsync(fd, DS4_OUT_ENDPOINT, DS5_OUT_BYTES, buf->leds, on_report,
						     (void *)generation) :
			       USB_WriteIntrMsg(fd, DS4_OUT_ENDPOINT, DS5_OUT_BYTES, buf->leds);
	}
	if (kind == PAD_DS4) {
		memset(buf->leds, 0, DS4_OUT_BYTES);
		buf->leds[0] = 0x05;
		buf->leds[1] = 0x03; /* rumble and light bar */
		buf->leds[4] = small;
		buf->leds[5] = level;
		buf->leds[8] = 0x40; /* light bar blue, as for player 1 */
		return async ? USB_WriteIntrMsgAsync(fd, DS4_OUT_ENDPOINT, DS4_OUT_BYTES, buf->leds, on_report,
						     (void *)generation) :
			       USB_WriteIntrMsg(fd, DS4_OUT_ENDPOINT, DS4_OUT_BYTES, buf->leds);
	}
	memcpy(buf->leds, led_report, LED_BYTES);
	buf->leds[1] = 0xff;
	buf->leds[2] = small ? 1 : 0;
	buf->leds[3] = 0xff;
	buf->leds[4] = level;
	return async ? USB_WriteCtrlMsgAsync(fd, USB_REQTYPE_INTERFACE_SET, USB_REQ_SETREPORT,
					     (USB_REPTYPE_OUTPUT << 8) | 0x01, 0, LED_BYTES, buf->leds, on_report,
					     (void *)generation) :
		       USB_WriteCtrlMsg(fd, USB_REQTYPE_INTERFACE_SET, USB_REQ_SETREPORT, (USB_REPTYPE_OUTPUT << 8) | 0x01,
					0, LED_BYTES, buf->leds);
}

/* EGC's USB start-up since it began working with replica DS3s: read 0xF2, write 0xF4, read 0xF5 and one input
 * report; then reports stream on the interrupt endpoint. A step that fails is logged, not fatal, as in EGC. */
static void start_ds3(u32 device_id)
{
	s32 op, host, in;

	memcpy(buf->wake, operational, sizeof operational);
	op = USB_WriteCtrlMsg(fd, USB_REQTYPE_INTERFACE_SET, USB_REQ_SETREPORT, (USB_REPTYPE_FEATURE << 8) | 0xf4, 0,
			      sizeof operational, buf->wake);
	host = USB_ReadCtrlMsg(fd, USB_REQTYPE_INTERFACE_GET, USB_REQ_GETREPORT, (USB_REPTYPE_FEATURE << 8) | 0xf5, 0,
			       HOST_BYTES, buf->wake);
	in = USB_ReadCtrlMsg(fd, USB_REQTYPE_INTERFACE_GET, USB_REQ_GETREPORT, (USB_REPTYPE_INPUT << 8) | 0x01, 0,
			     REPORT_BYTES, buf->report);
	logInfo("DS3: connected (device %08x, operational %d, host %d, input %d)\n", (unsigned)device_id, (int)op,
		(int)host, (int)in);
}

/* Nobody has published the SideWinder's endpoint, so it comes from the HID interface's descriptors. */
static bool find_endpoint(void)
{
	usb_devdesc desc;
	int c, i, e;

	sw_endpoint = 0;
	if (USB_GetDescriptors(fd, &desc) < 0)
		return false;
	for (c = 0; c < desc.bNumConfigurations && !sw_endpoint; c++) {
		const usb_configurationdesc *cfg = &desc.configurations[c];

		for (i = 0; i < cfg->bNumInterfaces && !sw_endpoint; i++) {
			const usb_interfacedesc *itf = &cfg->interfaces[i];

			for (e = 0; itf->bInterfaceClass == USB_CLASS_HID && e < itf->bNumEndpoints; e++) {
				const usb_endpointdesc *ep = &itf->endpoints[e];

				if ((ep->bmAttributes & 3) == USB_ENDPOINT_INTERRUPT &&
				    (ep->bEndpointAddress & USB_ENDPOINT_IN)) {
					sw_endpoint = ep->bEndpointAddress;
					sw_bytes = ep->wMaxPacketSize;
					logInfo("SideWinder: endpoint %02x, packet %u, interval %u\n", sw_endpoint,
						(unsigned)sw_bytes, (unsigned)ep->bInterval);
					break;
				}
			}
		}
	}
	USB_FreeDescriptors(&desc);
	return sw_endpoint != 0;
}

static bool open_sidewinder(u32 device_id)
{
	if (USB_OpenDevice(device_id, MS_VID, SIDEWINDER_PID, &fd) < 0) {
		fd = -1;
		return false;
	}
	kind = PAD_SIDEWINDER;
	pad_name = "SideWinder";
	lit = true;
	rumble_sent = rumble_want = 0;
	sw_logged = 0;
	if (!find_endpoint()) {
		sw_endpoint = 0x81;
		sw_bytes = 8;
		logInfo("SideWinder: no endpoint in its descriptors, trying 81\n");
	}
	sw_bytes = sw_bytes < SIDEWINDER_BYTES ? SIDEWINDER_BYTES : sw_bytes > 64 ? 64 : sw_bytes;
	logInfo("SideWinder: connected (device %08x)\n", (unsigned)device_id);
	return true;
}

static bool open_pad(void)
{
	usb_device_entry list[MAX_DEVICES];
	u8 count = 0;
	s32 r;
	int i;

	if (USB_GetDeviceList(list, MAX_DEVICES, USB_CLASS_HID, &count) < 0)
		return false;
	for (i = 0; i < count; i++) {
		if (list[i].vid == MS_VID && list[i].pid == SIDEWINDER_PID)
			return open_sidewinder(list[i].device_id);
		if (list[i].vid != SONY_VID ||
		    (list[i].pid != DS3_PID && list[i].pid != DS4_PID && list[i].pid != DS4V2_PID &&
		     list[i].pid != DS5_PID && list[i].pid != DS5_EDGE_PID))
			continue;
		if (USB_OpenDevice(list[i].device_id, SONY_VID, list[i].pid, &fd) < 0) {
			fd = -1;
			return false;
		}
		kind = list[i].pid == DS3_PID ? PAD_DS3 : list[i].pid == DS4_PID || list[i].pid == DS4V2_PID ? PAD_DS4 : PAD_DS5;
		edge = list[i].pid == DS5_EDGE_PID;
		pad_name = kind == PAD_DS3 ? "DS3" : kind == PAD_DS4 ? "DS4" : "DualSense";
		rumble_sent = rumble_want = 0;
		lit = kind != PAD_DS3;
		if (kind == PAD_DS5) {
			memset(buf->leds, 0, DS5_OUT_BYTES);
			buf->leds[0] = 0x02;
			buf->leds[39] = 0x02; /* light bar setup: fade out, as Linux does once before its first color */
			buf->leds[42] = 0x02;
			r = USB_WriteIntrMsg(fd, DS4_OUT_ENDPOINT, DS5_OUT_BYTES, buf->leds);
			logInfo("DualSense: light bar setup %d\n", (int)r);
		}
		if (kind != PAD_DS3) {
			r = send_rumble(false);
			logInfo("%s: connected (device %08x, %04x, light bar %d)\n", pad_name, (unsigned)list[i].device_id,
				list[i].pid, (int)r);
			return true;
		}
		r = USB_ReadCtrlMsg(fd, USB_REQTYPE_INTERFACE_GET, USB_REQ_GETREPORT, (USB_REPTYPE_FEATURE << 8) | 0xf2, 0,
				    WAKE_BYTES, buf->wake);
		if (r < 0) {
			logInfo("DS3: wake-up read failed (%d)\n", (int)r);
			USB_CloseDevice(&fd);
			fd = -1;
			return false;
		}
		start_ds3(list[i].device_id);
		return true;
	}
	return false;
}

static void close_pad(void)
{
	int i;

	for (i = 0; i < 100 && busy; i++)
		usleep(1000);
	generation++;
	busy = false;
	sending = false;
	if (fd >= 0 && rumble_sent) {
		rumble_want = 0;
		send_rumble(false);
	}
	rumble_sent = 0;
	if (fd >= 0)
		USB_CloseDevice(&fd);
	fd = -1;
	ready = false;
	waited = 0;
	memset(&last, 0, sizeof last);
}

static float axis(u8 raw)
{
	float v = ((float)raw - 128.0f) / 127.0f;

	return v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
}

/* DS4 report 0x01: bytes 1-2 left stick (y down); b[0] = d-pad hat (0 up, clockwise, 8 none) under Square, Cross,
 * Circle, Triangle (bits 4-7); b[1] bits from 0 = L1 R1 L2 R2 Share Options L3 R3; b[2] bit 0 = PS. b is byte 5 on
 * a DS4 and byte 8 on a DualSense, whose Create sits where Share was. */
static void parse_ds4(const u8 *r, const u8 *b)
{
	static const u32 hat[8] = {
		WPAD_CLASSIC_BUTTON_UP, WPAD_CLASSIC_BUTTON_UP | WPAD_CLASSIC_BUTTON_RIGHT, WPAD_CLASSIC_BUTTON_RIGHT,
		WPAD_CLASSIC_BUTTON_DOWN | WPAD_CLASSIC_BUTTON_RIGHT, WPAD_CLASSIC_BUTTON_DOWN,
		WPAD_CLASSIC_BUTTON_DOWN | WPAD_CLASSIC_BUTTON_LEFT, WPAD_CLASSIC_BUTTON_LEFT,
		WPAD_CLASSIC_BUTTON_UP | WPAD_CLASSIC_BUTTON_LEFT,
	};
	static const u32 faces[4] = {
		WPAD_CLASSIC_BUTTON_Y, WPAD_CLASSIC_BUTTON_B, WPAD_CLASSIC_BUTTON_A, WPAD_CLASSIC_BUTTON_X,
	};
	static const u32 b6[8] = {
		WPAD_CLASSIC_BUTTON_FULL_L, WPAD_CLASSIC_BUTTON_FULL_R, WPAD_CLASSIC_BUTTON_ZL, WPAD_CLASSIC_BUTTON_ZR,
		WPAD_CLASSIC_BUTTON_MINUS, WPAD_CLASSIC_BUTTON_PLUS, 0, 0,
	};
	u32 held = (b[0] & 0x0f) < 8 ? hat[b[0] & 0x0f] : 0;
	int i;

	for (i = 0; i < 4; i++)
		if (b[0] & (0x10u << i))
			held |= faces[i];
	for (i = 0; i < 8; i++)
		if (b[1] & (1u << i))
			held |= b6[i];
	if (b[2] & 1)
		held |= WPAD_CLASSIC_BUTTON_HOME;
	last.classic = held;
	last.x = axis(r[1]);
	last.y = -axis(r[2]);
}

/* Report 0x01, bits from 0: byte 2 = Select L3 R3 Start Up Right Down Left, byte 3 = L2 R2 L1 R1 Triangle Circle
 * Cross Square, byte 4 bit 0 = PS, bytes 6-7 = left stick (128 centered, y down). Faces map by position on the pad. */
static bool parse(const u8 *r)
{
	static const u32 b2[8] = {
		WPAD_CLASSIC_BUTTON_MINUS, 0, 0, WPAD_CLASSIC_BUTTON_PLUS,
		WPAD_CLASSIC_BUTTON_UP, WPAD_CLASSIC_BUTTON_RIGHT, WPAD_CLASSIC_BUTTON_DOWN, WPAD_CLASSIC_BUTTON_LEFT,
	};
	static const u32 b3[8] = {
		WPAD_CLASSIC_BUTTON_ZL, WPAD_CLASSIC_BUTTON_ZR, WPAD_CLASSIC_BUTTON_FULL_L, WPAD_CLASSIC_BUTTON_FULL_R,
		WPAD_CLASSIC_BUTTON_X, WPAD_CLASSIC_BUTTON_A, WPAD_CLASSIC_BUTTON_B, WPAD_CLASSIC_BUTTON_Y,
	};
	u32 held = 0;
	int i;

	/* an all-0xFF DS3 report would read as PS held, and a held PS quits; on the others byte 1 is the stick */
	if (r[0] != 0x01 || (kind == PAD_DS3 && r[1] == 0xff))
		return false;
	if (!shown) {
		shown = true;
		logInfo("%s: first report %02x %02x %02x %02x %02x %02x %02x %02x\n", pad_name, r[0], r[1], r[2], r[3], r[4],
			r[5], r[6], r[7]);
	}
	if (kind != PAD_DS3) {
		parse_ds4(r, r + (kind == PAD_DS4 ? 5 : 8));
		return true;
	}
	for (i = 0; i < 8; i++) {
		if (r[2] & (1u << i))
			held |= b2[i];
		if (r[3] & (1u << i))
			held |= b3[i];
	}
	if (r[4] & 1)
		held |= WPAD_CLASSIC_BUTTON_HOME;
	last.classic = held;
	last.x = axis(r[6]);
	last.y = -axis(r[7]);
	return true;
}

/* 4 bytes, no report ID: X and Y read 00 / 3F / 7F (left or up / center / right or down), then A B C X Y Z L R, then
 * Start and Mode. Faces map by position: A bottom, B right, X left, Y top. */
static bool parse_sidewinder(const u8 *r)
{
	static const u32 buttons[8] = {
		WPAD_CLASSIC_BUTTON_B, WPAD_CLASSIC_BUTTON_A, WPAD_CLASSIC_BUTTON_ZR, WPAD_CLASSIC_BUTTON_Y,
		WPAD_CLASSIC_BUTTON_X, WPAD_CLASSIC_BUTTON_ZL, WPAD_CLASSIC_BUTTON_FULL_L, WPAD_CLASSIC_BUTTON_FULL_R,
	};
	static u8 prev[SIDEWINDER_BYTES];
	u32 held = 0;
	int i;

	if (result < SIDEWINDER_BYTES)
		return false;
	if ((memcmp(prev, r, sizeof prev) != 0 || !sw_logged) && sw_logged < SIDEWINDER_LOG_REPORTS) {
		sw_logged++;
		logInfo("SideWinder: report %02x %02x %02x %02x\n", r[0], r[1], r[2], r[3]);
	}
	memcpy(prev, r, sizeof prev);
	held |= r[0] < 0x20 ? WPAD_CLASSIC_BUTTON_LEFT : r[0] > 0x5f ? WPAD_CLASSIC_BUTTON_RIGHT : 0;
	held |= r[1] < 0x20 ? WPAD_CLASSIC_BUTTON_UP : r[1] > 0x5f ? WPAD_CLASSIC_BUTTON_DOWN : 0;
	for (i = 0; i < 8; i++)
		if (r[2] & (1u << i))
			held |= buttons[i];
	if (r[3] & 1)
		held |= WPAD_CLASSIC_BUTTON_PLUS;
	if (r[3] & 2)
		held |= WPAD_CLASSIC_BUTTON_MINUS;
	if ((r[3] & 3) == 3)
		held = WPAD_CLASSIC_BUTTON_HOME; /* the pad has no HOME: Start + Mode held quits */
	last.classic = held;
	last.x = last.y = 0.0f;
	return true;
}

void Ds3_init(void)
{
	USB_Initialize();
	scan_wait = 0;
}

bool Ds3_poll(Ds3Pad *out)
{
	s32 r;

	if (Wii_hooksDs3(out))
		return true;
	if (fd < 0) {
		if (scan_wait-- > 0)
			return false;
		scan_wait = SCAN_FRAMES;
		if (!buffers() || !open_pad())
			return false;
	}
	/* the SideWinder may answer only when a button changes, so a quiet one is not a stuck one */
	if (busy && kind != PAD_SIDEWINDER && ++waited > STUCK_FRAMES) {
		logInfo("%s: no answer for %d frames, closed\n", pad_name, STUCK_FRAMES);
		close_pad();
		return false;
	}
	if (!busy) {
		bool fresh;

		waited = 0;
		if (ready && result < 0) {
			logInfo("%s: unplugged (%d)\n", pad_name, (int)result);
			close_pad();
			return false;
		}
		fresh = ready && !sending &&
			(kind == PAD_SIDEWINDER ? parse_sidewinder(buf->report) : parse(buf->report));
		ready = !sending;
		sending = false;
		/* LED 1 waits for the first report, as in EGC, so a lit LED tells a tester reports are arriving */
		if (rumble_want != rumble_sent || (fresh && !lit)) {
			lit = true;
			rumble_sent = rumble_want;
			sending = busy = true;
			if (send_rumble(true) < 0) {
				sending = busy = false;
				logInfo("%s: rumble report failed\n", pad_name);
			}
			*out = last;
			return true;
		}
		busy = true;
		r = USB_ReadIntrMsgAsync(fd,
					 kind == PAD_SIDEWINDER ? sw_endpoint :
						 kind == PAD_DS3 ? DS3_IN_ENDPOINT : DS4_IN_ENDPOINT,
					 kind == PAD_SIDEWINDER ? sw_bytes :
						 kind == PAD_DS3 ? REPORT_BYTES : DS4_REPORT_BYTES,
					 buf->report, on_report, (void *)generation);
		if (r < 0) {
			busy = false;
			logInfo("%s: report request failed (%d)\n", pad_name, (int)r);
			close_pad();
			return false;
		}
		ready = true;
	}
	*out = last;
	return true;
}

void Ds3_shutdown(void)
{
	close_pad();
}

void Ds3_rumble(float level)
{
	if (Ds3_hasMotor())
		rumble_want = level <= 0.0f ? 0 : level >= 1.0f ? 0xff : (u8)(level * 255.0f);
}

bool Ds3_hasMotor(void)
{
	return kind != PAD_SIDEWINDER;
}

bool Ds3_isPlaystation(void)
{
	return kind != PAD_SIDEWINDER;
}

const char *Ds3_name(void)
{
	return kind == PAD_SIDEWINDER ? "SideWinder" : "DualShock";
}
