// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * cxl-cel-check - dump a memdev's Command Effects Log (CEL) via libcxlmi and
 * report whether Clear Log (0403h) and Populate Log (0404h) are supported.
 *
 * Sequence:
 *   1. Get Supported Logs (0400h)   - find the CEL and its size
 *   2. Get Log (0401h) on the CEL    - list every supported opcode
 *   3. Get Log Capabilities (0402h)  - per-log clear/populate flags, if 0402h
 *                                      itself is in the CEL
 *
 * Exit status: 0 both Clear Log and Populate Log supported,
 *              1 at least one missing, 2 on error talking to the device.
 *
 * Build:
 *   cc -O2 -Wall -I../src -o cxl-cel-check cxl-cel-check.c \
 *      -L../build/src -lcxlmi -Wl,-rpath,$PWD/../build/src
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <libcxlmi.h>

#define OP_GET_SUPPORTED_LOGS		0x0400
#define OP_GET_LOG			0x0401
#define OP_GET_LOG_CAPS			0x0402
#define OP_CLEAR_LOG			0x0403
#define OP_POPULATE_LOG			0x0404
#define OP_GET_SUP_LOG_SUBLIST		0x0405

/* CXL r4.0 Table 8-269: Get Log Capabilities parameter flags */
#define LOG_CAP_CLEAR			(1U << 0)
#define LOG_CAP_POPULATE		(1U << 1)
#define LOG_CAP_AUTO_POPULATE		(1U << 2)
#define LOG_CAP_PERSIST_COLD_RESET	(1U << 3)

struct known_log {
	const char *name;
	uint8_t uuid[16];
};

/* CXL r4.0 Table 8-253: Log Identifiers */
static const struct known_log known_logs[] = {
	{ "Command Effects Log (CEL)",
	  { 0x0d, 0xa9, 0xc0, 0xb5, 0xbf, 0x41, 0x4b, 0x78,
	    0x8f, 0x79, 0x96, 0xb1, 0x62, 0x3b, 0x3f, 0x17 } },
	{ "Vendor Debug Log",
	  { 0x5e, 0x18, 0x19, 0xd9, 0x11, 0xa9, 0x40, 0x0c,
	    0x81, 0x1f, 0xd6, 0x07, 0x19, 0x40, 0x3d, 0x86 } },
	{ "Component State Dump Log",
	  { 0xb3, 0xfa, 0xb4, 0xcf, 0x01, 0xb6, 0x43, 0x32,
	    0x94, 0x3e, 0x5e, 0x99, 0x62, 0xf2, 0x35, 0x67 } },
	{ "DDR5 Error Check Scrub (ECS) Log",
	  { 0xf1, 0x72, 0x0d, 0x60, 0xa7, 0xa9, 0x43, 0x06,
	    0xa0, 0x03, 0x11, 0x94, 0x8f, 0x9e, 0x07, 0x7c } },
	{ "Media Test Capability Log",
	  { 0xe6, 0xdf, 0xa3, 0x2c, 0xd1, 0x3e, 0x4a, 0x5c,
	    0x8c, 0xa8, 0x99, 0xbe, 0xbb, 0xf7, 0x31, 0xa4 } },
	{ "Media Test Results Short Log",
	  { 0x2c, 0x25, 0x55, 0x22, 0x8c, 0xe4, 0x11, 0xec,
	    0xb9, 0x09, 0x02, 0x42, 0xac, 0x12, 0x00, 0x02 } },
	{ "Media Test Results Long Log",
	  { 0xc1, 0xfe, 0x0b, 0x3e, 0x7a, 0x00, 0x44, 0x8e,
	    0xa2, 0x4e, 0xa6, 0xaa, 0xbb, 0xfe, 0x58, 0x7a } },
};

static const struct known_log *lookup_log(const uint8_t *uuid)
{
	for (size_t i = 0; i < sizeof(known_logs) / sizeof(known_logs[0]); i++)
		if (!memcmp(uuid, known_logs[i].uuid, 16))
			return &known_logs[i];
	return NULL;
}

static void print_uuid(const uint8_t *u)
{
	for (int i = 0; i < 16; i++)
		printf("%02x%s", u[i],
		       (i == 3 || i == 5 || i == 7 || i == 9) ? "-" : "");
}

static const char *opcode_str(uint16_t op)
{
	switch (op) {
	case 0x0001: return "Identify";
	case 0x0002: return "Background Operation Status";
	case 0x0003: return "Get Response Message Limit";
	case 0x0004: return "Set Response Message Limit";
	case 0x0005: return "Request Abort Background Operation";
	case 0x0100: return "Get Event Records";
	case 0x0101: return "Clear Event Records";
	case 0x0102: return "Get Event Interrupt Policy";
	case 0x0103: return "Set Event Interrupt Policy";
	case 0x0104: return "Get MCTP Event Interrupt Policy";
	case 0x0105: return "Set MCTP Event Interrupt Policy";
	case 0x0106: return "Event Notification";
	case 0x0200: return "Get FW Info";
	case 0x0201: return "Transfer FW";
	case 0x0202: return "Activate FW";
	case 0x0300: return "Get Timestamp";
	case 0x0301: return "Set Timestamp";
	case 0x0400: return "Get Supported Logs";
	case 0x0401: return "Get Log";
	case 0x0402: return "Get Log Capabilities";
	case 0x0403: return "Clear Log";
	case 0x0404: return "Populate Log";
	case 0x0405: return "Get Supported Logs Sub-List";
	case 0x0500: return "Get Supported Features";
	case 0x0501: return "Get Feature";
	case 0x0502: return "Set Feature";
	case 0x0600: return "Perform Maintenance";
	case 0x4000: return "Identify Memory Device";
	case 0x4100: return "Get Partition Info";
	case 0x4101: return "Set Partition Info";
	case 0x4102: return "Get LSA";
	case 0x4103: return "Set LSA";
	case 0x4200: return "Get Health Info";
	case 0x4201: return "Get Alert Configuration";
	case 0x4202: return "Set Alert Configuration";
	case 0x4203: return "Get Shutdown State";
	case 0x4204: return "Set Shutdown State";
	case 0x4300: return "Get Poison List";
	case 0x4301: return "Inject Poison";
	case 0x4302: return "Clear Poison";
	case 0x4303: return "Get Scan Media Capabilities";
	case 0x4304: return "Scan Media";
	case 0x4305: return "Get Scan Media Results";
	case 0x4400: return "Sanitize";
	case 0x4401: return "Secure Erase";
	case 0x4402: return "Media Operations";
	case 0x4500: return "Get Security State";
	case 0x4501: return "Set Passphrase";
	case 0x4502: return "Disable Passphrase";
	case 0x4503: return "Unlock";
	case 0x4504: return "Freeze Security State";
	case 0x4505: return "Passphrase Secure Erase";
	case 0x4600: return "Security Send";
	case 0x4601: return "Security Receive";
	case 0x4700: return "Get SLD QoS Control";
	case 0x4701: return "Set SLD QoS Control";
	case 0x4702: return "Get SLD QoS Status";
	case 0x4800: return "Get Dynamic Capacity Configuration";
	case 0x4801: return "Get Dynamic Capacity Extent List";
	case 0x4802: return "Add Dynamic Capacity Response";
	case 0x4803: return "Release Dynamic Capacity";
	case 0x5100: return "Identify Switch Device";
	case 0x5101: return "Get Physical Port State";
	case 0x5102: return "Physical Port Control";
	case 0x5600: return "Get DCD Info";
	case 0x5601: return "Get Host DC Region Configuration";
	case 0x5602: return "Set DC Region Configuration";
	case 0x5603: return "Get DC Region Extent Lists";
	case 0x5604: return "Initiate Dynamic Capacity Add";
	case 0x5605: return "Initiate Dynamic Capacity Release";
	default:
		return (op >= 0xC000) ? "vendor specific" : "unknown";
	}
}

/* CXL r4.0 Table 8-254: Command Effects, bit 0..8 */
static void print_effects(uint16_t fx)
{
	static const char * const bits[] = {
		"ConfigChange(cold)", "ConfigChange(imm)", "DataChange(imm)",
		"PolicyChange(imm)", "LogChange(imm)", "SecurityStateChange",
		"BackgroundOperation", "SecondaryMboxSupported",
		"ReqAbortBgSupported",
	};
	bool first = true;

	for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); i++) {
		if (!(fx & (1U << i)))
			continue;
		printf("%s%s", first ? "" : ",", bits[i]);
		first = false;
	}
	if (first)
		printf("-");
}

static void print_log_caps(struct cxlmi_endpoint *ep, const uint8_t *uuid)
{
	struct cxlmi_cmd_get_log_capabilities_req in;
	struct cxlmi_cmd_get_log_capabilities_rsp out;
	uint32_t f;
	int rc;

	memcpy(in.uuid, uuid, sizeof(in.uuid));
	rc = cxlmi_cmd_get_log_capabilities(ep, NULL, &in, &out);
	if (rc) {
		printf("      Get Log Capabilities failed (rc %d)\n", rc);
		return;
	}
	f = out.parameter_flags;
	printf("      caps 0x%08x:%s%s%s%s%s\n", f,
	       f & LOG_CAP_CLEAR ? " clear" : "",
	       f & LOG_CAP_POPULATE ? " populate" : "",
	       f & LOG_CAP_AUTO_POPULATE ? " auto-populate" : "",
	       f & LOG_CAP_PERSIST_COLD_RESET ? " persist-cold-reset" : "",
	       f & 0xf ? "" : " (none)");
}

static void usage(const char *me)
{
	fprintf(stderr, "usage: %s [-d memdev] [-v]\n"
		"  -d  memdev under /dev/cxl (default mem0)\n"
		"  -v  verbose libcxlmi logging\n", me);
}

int main(int argc, char **argv)
{
	const char *memdev = "mem0";
	int loglevel = LOG_WARNING;
	struct cxlmi_ctx *ctx;
	struct cxlmi_endpoint *ep;
	struct cxlmi_cmd_get_supported_logs_rsp *gsl;
	struct cxlmi_cmd_get_log_req req = { 0 };
	struct cxlmi_cmd_get_log_cel_rsp *cel = NULL;
	const uint8_t *cel_uuid = known_logs[0].uuid;
	uint32_t cel_size = 0;
	size_t nent;
	bool have_clear = false, have_populate = false, have_caps = false;
	int opt, rc, ret = 2;

	while ((opt = getopt(argc, argv, "d:vh")) != -1) {
		switch (opt) {
		case 'd': memdev = optarg; break;
		case 'v': loglevel = LOG_DEBUG; break;
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 2;
		}
	}

	ctx = cxlmi_new_ctx(stderr, loglevel);
	if (!ctx) {
		fprintf(stderr, "cxlmi_new_ctx failed\n");
		return 2;
	}

	ep = cxlmi_open(ctx, memdev);
	if (!ep) {
		fprintf(stderr, "cxlmi_open(%s) failed: %s\n", memdev,
			strerror(errno));
		goto out_ctx;
	}

	gsl = calloc(1, sizeof(*gsl) +
		     CXLMI_MAX_SUPPORTED_LOGS * sizeof(gsl->entries[0]));
	if (!gsl)
		goto out_ep;

	rc = cxlmi_cmd_get_supported_logs(ep, NULL, gsl);
	if (rc) {
		fprintf(stderr, "Get Supported Logs failed (rc %d)\n", rc);
		goto out_gsl;
	}

	printf("%s: %u supported log(s)\n", memdev,
	       gsl->num_supported_log_entries);
	for (int i = 0; i < gsl->num_supported_log_entries &&
			i < CXLMI_MAX_SUPPORTED_LOGS; i++) {
		const struct known_log *kl = lookup_log(gsl->entries[i].uuid);

		printf("  ");
		print_uuid(gsl->entries[i].uuid);
		printf("  size %6u  %s\n", gsl->entries[i].log_size,
		       kl ? kl->name : "unknown/vendor");
		if (kl == &known_logs[0])
			cel_size = gsl->entries[i].log_size;
	}

	if (!cel_size) {
		fprintf(stderr, "device does not advertise a CEL\n");
		goto out_gsl;
	}

	nent = cel_size / sizeof(*cel);
	cel = calloc(1, sizeof(*cel) + cel_size);
	if (!cel)
		goto out_gsl;

	memcpy(req.uuid, cel_uuid, sizeof(req.uuid));
	req.offset = 0;
	req.length = cel_size;
	rc = cxlmi_cmd_get_log_cel(ep, NULL, &req, cel);
	if (rc) {
		fprintf(stderr, "Get Log (CEL) failed (rc %d)\n", rc);
		goto out_cel;
	}

	printf("\nCommand Effects Log: %zu command(s)\n", nent);
	for (size_t i = 0; i < nent; i++) {
		printf("  %#06x  %-38s effects 0x%04x  ", cel[i].opcode,
		       opcode_str(cel[i].opcode), cel[i].command_effect);
		print_effects(cel[i].command_effect);
		putchar('\n');
		switch (cel[i].opcode) {
		case OP_CLEAR_LOG:    have_clear = true;    break;
		case OP_POPULATE_LOG: have_populate = true; break;
		case OP_GET_LOG_CAPS: have_caps = true;     break;
		}
	}

	if (have_caps) {
		printf("\nPer-log capabilities (Get Log Capabilities 0402h):\n");
		for (int i = 0; i < gsl->num_supported_log_entries &&
				i < CXLMI_MAX_SUPPORTED_LOGS; i++) {
			const struct known_log *kl =
				lookup_log(gsl->entries[i].uuid);

			printf("  %s\n", kl ? kl->name : "unknown/vendor log");
			print_log_caps(ep, gsl->entries[i].uuid);
		}
	} else {
		printf("\nGet Log Capabilities (0402h) not in CEL; skipping "
		       "per-log flags\n");
	}

	printf("\nClear Log    (0403h): %s\n",
	       have_clear ? "SUPPORTED" : "not supported");
	printf("Populate Log (0404h): %s\n",
	       have_populate ? "SUPPORTED" : "not supported");

	ret = (have_clear && have_populate) ? 0 : 1;

out_cel:
	free(cel);
out_gsl:
	free(gsl);
out_ep:
	cxlmi_close(ep);
out_ctx:
	cxlmi_free_ctx(ctx);
	return ret;
}
