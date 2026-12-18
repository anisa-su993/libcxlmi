// SPDX-License-Identifier: GPL-2.0
/*
 * cxl-poplog-test - basic Populate Log / Clear Log exercise through the
 * kernel's native CXL_MEM_SEND_COMMAND ids (not RAW), i.e. the uapi path
 * added by "cxl/mbox: Allow userspace background commands" and
 * "cxl/mbox: Add Populate Log support".
 *
 * Sequence:
 *   0. CXL_MEM_QUERY_COMMANDS: POPULATE_LOG / CLEAR_LOG / GET_LOG enabled?
 *   1. Get Log on the target log        - baseline
 *   2. Populate Log                      - expect RC 0 or 1 (Background Started)
 *   3. Get Log, polled                   - RC 5 (Retry) until populated
 *   4. Clear Log                         - expect RC 0
 *   5. Get Log                           - post-clear contents
 *   6. (-x) Populate twice back to back  - 2nd should be accepted (abort+restart)
 *                                         or EBUSY, depending on timing
 *
 * Default target: Component State Dump Log (b3fab4cf-...), 80 bytes on mem0.
 *
 * Needs the uapi header from a kernel carrying the Populate Log patch:
 *   make -C <linux> headers_install INSTALL_HDR_PATH=/path/to/hdr
 *   cc -O2 -Wall -I/path/to/hdr/include -o cxl-poplog-test cxl-poplog-test.c
 * No libcxlmi dependency.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#ifndef BIT
#define BIT(n) (1U << (n))
#endif
#include <linux/cxl_mem.h>

static const uint8_t comp_state_dump_uuid[16] = {
	0xb3, 0xfa, 0xb4, 0xcf, 0x01, 0xb6, 0x43, 0x32,
	0x94, 0x3e, 0x5e, 0x99, 0x62, 0xf2, 0x35, 0x67,
};

static const char *rc_str(uint32_t rc)
{
	static const char * const t[] = {
		"Success", "Background Command Started", "Invalid Input",
		"Unsupported", "Internal Error", "Retry Required", "Busy",
		"Media Disabled", "FW Transfer in Progress",
		"FW Transfer Out of Order", "FW Authentication Failed",
		"Invalid Slot", "Activation Failed, FW Rolled Back",
		"Activation Failed, Cold Reset Required",
		"Invalid Handle", "Invalid Physical Address",
		"Inject Poison Limit Reached", "Permanent Media Failure",
		"Aborted", "Invalid Security State", "Incorrect Passphrase",
		"Unsupported Mailbox", "Invalid Payload Length",
		"Invalid Log", "Interrupted", "Unsupported Feature Version",
		"Unsupported Feature Selection Value", "Feature Transfer in Progress",
		"Feature Transfer Out of Order", "Resources Exhausted",
		"Invalid Extent List", "Transfer Out of Order",
		"Request Abort Not Supported",
	};
	return rc < sizeof(t) / sizeof(t[0]) ? t[rc] : "Unknown";
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void hexdump(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i += 16) {
		printf("      %04zx  ", i);
		for (size_t j = 0; j < 16 && i + j < len; j++)
			printf("%02x%s", buf[i + j], j == 7 ? "  " : " ");
		printf("\n");
	}
}

/*
 * Returns 0 if the ioctl completed (device RC in *retval), -errno otherwise.
 */
static int send(int fd, uint32_t id, const void *in, uint32_t in_sz,
		void *out, uint32_t out_sz, uint32_t *retval,
		uint32_t *out_len, double *ms)
{
	struct cxl_send_command cmd = {
		.id = id,
		.in.size = in_sz,
		.in.payload = (uint64_t)(uintptr_t)in,
		.out.size = out_sz,
		.out.payload = (uint64_t)(uintptr_t)out,
	};
	double t0 = now_ms();
	int rc = ioctl(fd, CXL_MEM_SEND_COMMAND, &cmd);
	int err = errno;

	*ms = now_ms() - t0;
	*retval = cmd.retval;
	if (out_len)
		*out_len = cmd.out.size;
	return rc < 0 ? -err : 0;
}

static int query_commands(int fd)
{
	struct cxl_mem_query_commands *q;
	uint32_t n;
	int rc;
	bool have_pop = false, have_clr = false, have_get = false;

	q = calloc(1, sizeof(*q));
	if (!q)
		return -ENOMEM;
	q->n_commands = 0;
	rc = ioctl(fd, CXL_MEM_QUERY_COMMANDS, q);
	if (rc < 0) {
		rc = -errno;
		free(q);
		return rc;
	}
	n = q->n_commands;
	free(q);
	q = calloc(1, sizeof(*q) + n * sizeof(q->commands[0]));
	if (!q)
		return -ENOMEM;
	q->n_commands = n;
	if (ioctl(fd, CXL_MEM_QUERY_COMMANDS, q) < 0) {
		rc = -errno;
		free(q);
		return rc;
	}

	printf("[0] CXL_MEM_QUERY_COMMANDS: %u commands known to kernel\n", n);
	for (uint32_t i = 0; i < q->n_commands; i++) {
		struct cxl_command_info *c = &q->commands[i];
		bool en = c->flags & CXL_MEM_COMMAND_FLAG_ENABLED;
		const char *name = c->id < sizeof(cxl_command_names) /
				   sizeof(cxl_command_names[0]) ?
				   cxl_command_names[c->id].name : "?";

		if (c->id == CXL_MEM_COMMAND_ID_POPULATE_LOG ||
		    c->id == CXL_MEM_COMMAND_ID_CLEAR_LOG ||
		    c->id == CXL_MEM_COMMAND_ID_GET_LOG ||
		    c->id == CXL_MEM_COMMAND_ID_GET_LOG_CAPS)
			printf("    id %2u %-28s %s%s in=%d out=%d\n", c->id,
			       name, en ? "ENABLED" : "disabled",
			       c->flags & CXL_MEM_COMMAND_FLAG_EXCLUSIVE ?
			       " (kernel-exclusive)" : "",
			       c->size_in, c->size_out);
		if (en && c->id == CXL_MEM_COMMAND_ID_POPULATE_LOG)
			have_pop = true;
		if (en && c->id == CXL_MEM_COMMAND_ID_CLEAR_LOG)
			have_clr = true;
		if (en && c->id == CXL_MEM_COMMAND_ID_GET_LOG)
			have_get = true;
	}
	free(q);

	if (!have_pop || !have_clr || !have_get) {
		printf("    missing:%s%s%s\n", have_get ? "" : " GET_LOG",
		       have_pop ? "" : " POPULATE_LOG",
		       have_clr ? "" : " CLEAR_LOG");
		return -ENOTTY;
	}
	return 0;
}

struct get_log_in {
	uint8_t uuid[16];
	uint32_t offset;
	uint32_t length;
} __attribute__((packed));

/* Returns device RC (>=0) or -errno. Fills out/out_len on RC 0. */
static int get_log(int fd, const uint8_t *uuid, uint8_t *out, uint32_t len,
		   uint32_t *out_len, double *ms)
{
	struct get_log_in in = { .offset = 0, .length = len };
	uint32_t rv;
	int rc;

	memcpy(in.uuid, uuid, 16);
	rc = send(fd, CXL_MEM_COMMAND_ID_GET_LOG, &in, sizeof(in), out, len,
		  &rv, out_len, ms);
	return rc ? rc : (int)rv;
}

static int uuid_cmd(int fd, uint32_t id, const uint8_t *uuid, uint32_t *rv,
		    double *ms)
{
	uint8_t in[16];

	memcpy(in, uuid, 16);
	return send(fd, id, in, sizeof(in), NULL, 0, rv, NULL, ms);
}

static void report(const char *what, int rc, uint32_t rv, double ms);

/* Same 16-byte-uuid command, but via CXL_MEM_COMMAND_ID_RAW with the opcode. */
static int uuid_cmd_raw(int fd, uint16_t opcode, const uint8_t *uuid,
			uint32_t *rv, double *ms)
{
	struct cxl_send_command cmd = {
		.id = CXL_MEM_COMMAND_ID_RAW,
		.raw.opcode = opcode,
		.in.size = 16,
		.in.payload = (uint64_t)(uintptr_t)uuid,
	};
	double t0 = now_ms();
	int rc = ioctl(fd, CXL_MEM_SEND_COMMAND, &cmd);
	int err = errno;

	*ms = now_ms() - t0;
	*rv = cmd.retval;
	return rc < 0 ? -err : 0;
}

/*
 * The kernel only lets the native CLEAR_LOG id clear the Vendor Debug Log
 * (cxl_payload_from_user_allowed(), commit 206f9fa9d555): anything else gets
 * EBUSY before reaching the device. Report that, then clear via RAW 0403h so
 * the rest of the sequence still runs.
 */
static int clear_log(int fd, const uint8_t *uuid, const char *label)
{
	uint32_t rv;
	double ms;
	int rc;

	rc = uuid_cmd(fd, CXL_MEM_COMMAND_ID_CLEAR_LOG, uuid, &rv, &ms);
	report(label, rc, rv, ms);
	if (rc == -EBUSY) {
		printf("    native CLEAR_LOG refused by kernel policy (only the "
		       "Vendor Debug Log uuid is allowed)\n");
		rc = uuid_cmd_raw(fd, 0x0403, uuid, &rv, &ms);
		report("Clear Log via RAW 0403h", rc, rv, ms);
		if (rc == -EBUSY) {
			printf("    RAW path hits the same uuid filter: this log "
			       "cannot be cleared from userspace on this kernel "
			       "(SKIPPED, not a device failure)\n");
			return 1;	/* skipped */
		}
	}
	return rc < 0 ? rc : (int)rv;
}

static void report(const char *what, int rc, uint32_t rv, double ms)
{
	if (rc < 0)
		printf("    %s: ioctl failed: %s (%d) after %.1f ms\n", what,
		       strerror(-rc), -rc, ms);
	else
		printf("    %s: RC %u (%s), %.1f ms\n", what, rv, rc_str(rv),
		       ms);
}

/* CXL r4.0 Table 8-256: Component State Dump Log Format (64-byte header) */
static void show_log(const uint8_t *buf, uint32_t len)
{
	uint32_t dlen, flags;
	uint64_t ts;
	uint16_t handle;
	bool zero_uuid = true;

	printf("    %u bytes:\n", len);
	hexdump(buf, len);
	if (len < 0x24) {
		printf("    (shorter than the 24h bytes needed to decode)\n");
		return;
	}
	memcpy(&dlen, buf + 0x00, 4);
	memcpy(&handle, buf + 0x06, 2);
	memcpy(&ts, buf + 0x08, 8);
	memcpy(&flags, buf + 0x20, 4);
	for (int i = 0; i < 16; i++)
		if (buf[0x10 + i])
			zero_uuid = false;

	printf("    dump data length      %u\n", dlen);
	printf("    auto-pop trigger cnt  %u\n", buf[0x04]);
	printf("    event log / handle    %u / %u%s\n", buf[0x05], handle,
	       handle ? "" : " (none)");
	printf("    timestamp             %llu ns\n", (unsigned long long)ts);
	printf("    format uuid           ");
	if (zero_uuid)
		printf("(not indicated)\n");
	else {
		for (int i = 0; i < 16; i++)
			printf("%02x", buf[0x10 + i]);
		putchar('\n');
	}
	printf("    flags                 0x%08x%s\n", flags,
	       flags & 1 ? " AUTO-POPULATED (manual populate was overwritten)"
			 : " (manual/empty)");
	if (len > 0x40)
		printf("    dump data area        %u byte(s) returned past the "
		       "64-byte header\n", len - 0x40);
}

/* Poll Get Log until it stops saying Retry Required. Returns final RC. */
static int poll_get_log(int fd, const uint8_t *uuid, uint8_t *buf,
			uint32_t len, uint32_t *out_len, int max_secs)
{
	double t0 = now_ms(), ms;
	int tries = 0, rc;

	for (;;) {
		rc = get_log(fd, uuid, buf, len, out_len, &ms);
		tries++;
		if (rc != 5 /* Retry Required */ && rc != 6 /* Busy */ &&
		    rc != -EBUSY)
			break;
		if ((now_ms() - t0) / 1e3 > max_secs)
			break;
		usleep(200 * 1000);
	}
	printf("    polled Get Log %d time(s) over %.1f s, final: ", tries,
	       (now_ms() - t0) / 1e3);
	if (rc < 0)
		printf("ioctl %s\n", strerror(-rc));
	else
		printf("RC %d (%s)\n", rc, rc_str(rc));
	return rc;
}

static void usage(const char *me)
{
	fprintf(stderr,
		"usage: %s [-d memdev] [-l len] [-u uuidhex] [-t secs] [-x] [-C]\n"
		"  -d  memdev under /dev/cxl (default mem0)\n"
		"  -l  log length to read (default 80)\n"
		"  -u  32 hex chars, log uuid (default Component State Dump)\n"
		"  -t  max seconds to poll for population (default 60)\n"
		"  -x  also run the double-populate (abort/restart) check\n"
		"  -C  skip Clear Log\n", me);
}

static int parse_uuid(const char *s, uint8_t *u)
{
	if (strlen(s) != 32)
		return -1;
	for (int i = 0; i < 16; i++) {
		unsigned v;

		if (sscanf(s + 2 * i, "%2x", &v) != 1)
			return -1;
		u[i] = v;
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *memdev = "mem0";
	uint8_t uuid[16];
	uint32_t len = 80, rv, out_len;
	int max_secs = 60, opt, fd, rc, fails = 0, skipped = 0;
	bool extra = false, do_clear = true;
	uint8_t *buf;
	char path[128];
	double ms;

	memcpy(uuid, comp_state_dump_uuid, 16);
	while ((opt = getopt(argc, argv, "d:l:u:t:xCh")) != -1) {
		switch (opt) {
		case 'd': memdev = optarg; break;
		case 'l': len = strtoul(optarg, NULL, 0); break;
		case 'u':
			if (parse_uuid(optarg, uuid)) {
				fprintf(stderr, "bad uuid\n");
				return 2;
			}
			break;
		case 't': max_secs = atoi(optarg); break;
		case 'x': extra = true; break;
		case 'C': do_clear = false; break;
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 2;
		}
	}

	snprintf(path, sizeof(path), "/dev/cxl/%s", memdev);
	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return 2;
	}
	buf = calloc(1, len);
	if (!buf)
		return 2;

	printf("device %s, log uuid ", path);
	for (int i = 0; i < 16; i++)
		printf("%02x", uuid[i]);
	printf(", length %u\n\n", len);

	rc = query_commands(fd);
	if (rc) {
		printf("    -> %s\n", strerror(-rc));
		printf("\nkernel does not expose the needed command ids; "
		       "is the patched kernel running?\n");
		return 1;
	}

	printf("\n[1] baseline Get Log\n");
	rc = get_log(fd, uuid, buf, len, &out_len, &ms);
	report("Get Log", rc < 0 ? rc : 0, rc < 0 ? 0 : rc, ms);
	if (rc == 0)
		show_log(buf, out_len);

	printf("\n[2] Populate Log\n");
	rc = uuid_cmd(fd, CXL_MEM_COMMAND_ID_POPULATE_LOG, uuid, &rv, &ms);
	report("Populate Log", rc, rv, ms);
	if (rc < 0 || (rv != 0 && rv != 1)) {
		fails++;
		printf("    FAIL: expected Success or Background Started\n");
	} else {
		printf("    %s\n", rv == 1 ?
		       "background command started; kernel returned immediately" :
		       "completed synchronously");
	}

	printf("\n[3] Get Log until populated\n");
	memset(buf, 0, len);
	rc = poll_get_log(fd, uuid, buf, len, &out_len, max_secs);
	if (rc == 0)
		show_log(buf, out_len);
	else
		fails++;

	if (do_clear) {
		printf("\n[4] Clear Log\n");
		rc = clear_log(fd, uuid, "Clear Log (native id)");
		if (rc == 1)
			skipped++;
		else if (rc != 0)
			fails++;

		printf("\n[5] Get Log after clear\n");
		memset(buf, 0, len);
		rc = poll_get_log(fd, uuid, buf, len, &out_len, 10);
		if (rc == 0)
			show_log(buf, out_len);
		else
			printf("    (non-success after clear; device may "
			       "report an empty log this way)\n");
	}

	if (extra) {
		uint32_t rv2;
		double ms2;
		int rc2;

		printf("\n[6] double Populate Log (user bgcmd cancels user bgcmd)\n");
		rc = uuid_cmd(fd, CXL_MEM_COMMAND_ID_POPULATE_LOG, uuid, &rv, &ms);
		rc2 = uuid_cmd(fd, CXL_MEM_COMMAND_ID_POPULATE_LOG, uuid, &rv2, &ms2);
		report("1st Populate", rc, rv, ms);
		report("2nd Populate", rc2, rv2, ms2);
		if (rc2 == -EBUSY)
			printf("    2nd got EBUSY: abort was refused or the "
			       "poller still owns the bg slot\n");
		else if (rc2 == 0 && (rv2 == 0 || rv2 == 1))
			printf("    2nd accepted: 1st was already done or was "
			       "aborted via 0005h\n");
		else
			fails++;
		printf("    (2nd Populate took %.3f ms; an abort via 0005h "
		       "was attempted by the kernel if the 1st was still running)\n",
		       ms2);
		memset(buf, 0, len);
		rc = poll_get_log(fd, uuid, buf, len, &out_len, max_secs);
		if (rc == 0)
			show_log(buf, out_len);
		else
			fails++;
		if (do_clear)
			clear_log(fd, uuid, "cleanup Clear Log (native id)");
	}

	printf("\n%s (%d failure%s, %d skipped)\n", fails ? "FAILED" : "PASSED",
	       fails, fails == 1 ? "" : "s", skipped);
	free(buf);
	close(fd);
	return fails ? 1 : 0;
}
