// SPDX-License-Identifier: GPL-2.0-only
/*
 * Inject a Qualcomm XTRA predicted-orbits file into the QMI LOC service.
 *
 * The stock modem firmware stores an old XTRA database and advertises the
 * Qualcomm xtrapath HTTP servers.  Feeding a fresh XTRA3 file lets the GNSS
 * engine know satellite orbits before it has decoded broadcast ephemeris,
 * which is the difference between a quick assisted fix and a long/cold
 * search.  Time should be set first (gkiw-ntp + qmicli --loc-inject-time);
 * the boot AGPS hook does that before invoking this helper.
 *
 * Usage: gkiw-gnss-xtra [-m predicted|xtra] [-c bytes] <xtra-file>
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libqmi-glib.h>
#include <libqrtr-glib.h>
#include <gio/gio.h>

#define MAX_PART 1024

static GMainLoop *loop;
static QrtrBus *g_bus;
static QmiDevice *g_device;
static QmiClientLoc *g_loc;

static unsigned char *file_buf;
static size_t file_len;
static unsigned int part_num;
static unsigned int total_parts;
static unsigned int chunk_size = MAX_PART;
static int use_xtra_msg;
static gboolean part_resp_done, part_ind_done;
static int failed;

static void fail(const char *msg)
{
	failed = 1;
	fprintf(stderr, "gkiw-gnss-xtra: %s\n", msg);
	if (loop)
		g_main_loop_quit(loop);
}

static void send_part(void);

static void maybe_next_part(void)
{
	if (!part_resp_done || !part_ind_done)
		return;
	part_resp_done = FALSE;
	part_ind_done = FALSE;
	part_num++;
	if (part_num <= total_parts) {
		send_part();
		return;
	}
	printf("gkiw-gnss-xtra: injected %u parts (%zu bytes) as %s\n",
	       total_parts, file_len,
	       use_xtra_msg ? "XTRA data" : "predicted orbits");
	fflush(stdout);
	if (loop)
		g_main_loop_quit(loop);
}

static void predicted_indication(QmiClientLoc *client,
				 QmiIndicationLocInjectPredictedOrbitsDataOutput *output,
				 gpointer user_data)
{
	QmiLocIndicationStatus status = QMI_LOC_INDICATION_STATUS_GENERAL_FAILURE;
	guint16 part = 0;
	GError *error = NULL;

	(void)client;
	(void)user_data;
	qmi_indication_loc_inject_predicted_orbits_data_output_get_part_number(
		output, &part, NULL);
	if (!qmi_indication_loc_inject_predicted_orbits_data_output_get_indication_status(
		    output, &status, &error)) {
		fprintf(stderr,
			"gkiw-gnss-xtra: part %u indication status missing: %s\n",
			part_num, error ? error->message : "unknown");
		g_clear_error(&error);
		fail("predicted orbits indication failed");
		return;
	}
	if (status != QMI_LOC_INDICATION_STATUS_SUCCESS) {
		fprintf(stderr,
			"gkiw-gnss-xtra: part %u indication status=%d\n",
			part, (int)status);
		fail("predicted orbits injection rejected");
		return;
	}
	part_ind_done = TRUE;
	maybe_next_part();
}

static void xtra_indication(QmiClientLoc *client,
			    QmiIndicationLocInjectXtraDataOutput *output,
			    gpointer user_data)
{
	QmiLocIndicationStatus status = QMI_LOC_INDICATION_STATUS_GENERAL_FAILURE;
	guint16 part = 0;
	GError *error = NULL;

	(void)client;
	(void)user_data;
	qmi_indication_loc_inject_xtra_data_output_get_part_number(
		output, &part, NULL);
	if (!qmi_indication_loc_inject_xtra_data_output_get_indication_status(
		    output, &status, &error)) {
		fprintf(stderr,
			"gkiw-gnss-xtra: part %u indication status missing: %s\n",
			part_num, error ? error->message : "unknown");
		g_clear_error(&error);
		fail("XTRA indication failed");
		return;
	}
	if (status != QMI_LOC_INDICATION_STATUS_SUCCESS) {
		fprintf(stderr,
			"gkiw-gnss-xtra: part %u indication status=%d\n",
			part, (int)status);
		fail("XTRA injection rejected");
		return;
	}
	part_ind_done = TRUE;
	maybe_next_part();
}

static void predicted_ready(QmiClientLoc *client, GAsyncResult *res,
			    gpointer user_data)
{
	GError *error = NULL;
	QmiMessageLocInjectPredictedOrbitsDataOutput *out;

	(void)user_data;
	out = qmi_client_loc_inject_predicted_orbits_data_finish(client, res,
								&error);
	if (!out) {
		fprintf(stderr, "gkiw-gnss-xtra: part %u finish: %s\n",
			part_num, error ? error->message : "unknown");
		g_clear_error(&error);
		fail("predicted orbits response failed");
		return;
	}
	if (!qmi_message_loc_inject_predicted_orbits_data_output_get_result(
		    out, &error)) {
		fprintf(stderr, "gkiw-gnss-xtra: part %u result: %s\n",
			part_num, error ? error->message : "unknown");
		qmi_message_loc_inject_predicted_orbits_data_output_unref(out);
		g_clear_error(&error);
		fail("predicted orbits request rejected");
		return;
	}
	qmi_message_loc_inject_predicted_orbits_data_output_unref(out);
	part_resp_done = TRUE;
	maybe_next_part();
}

static void xtra_ready(QmiClientLoc *client, GAsyncResult *res,
		       gpointer user_data)
{
	GError *error = NULL;
	QmiMessageLocInjectXtraDataOutput *out;

	(void)user_data;
	out = qmi_client_loc_inject_xtra_data_finish(client, res, &error);
	if (!out) {
		fprintf(stderr, "gkiw-gnss-xtra: part %u finish: %s\n",
			part_num, error ? error->message : "unknown");
		g_clear_error(&error);
		fail("XTRA response failed");
		return;
	}
	if (!qmi_message_loc_inject_xtra_data_output_get_result(out, &error)) {
		fprintf(stderr, "gkiw-gnss-xtra: part %u result: %s\n",
			part_num, error ? error->message : "unknown");
		qmi_message_loc_inject_xtra_data_output_unref(out);
		g_clear_error(&error);
		fail("XTRA request rejected");
		return;
	}
	qmi_message_loc_inject_xtra_data_output_unref(out);
	part_resp_done = TRUE;
	maybe_next_part();
}

static void send_part(void)
{
	size_t off = (size_t)(part_num - 1) * chunk_size;
	size_t n = file_len - off;
	GArray *data;

	if (n > chunk_size)
		n = chunk_size;
	data = g_array_sized_new(FALSE, FALSE, 1, (guint)n);
	g_array_append_vals(data, file_buf + off, (guint)n);

	if (use_xtra_msg) {
		QmiMessageLocInjectXtraDataInput *in =
			qmi_message_loc_inject_xtra_data_input_new();

		qmi_message_loc_inject_xtra_data_input_set_total_size(
			in, (guint32)file_len, NULL);
		qmi_message_loc_inject_xtra_data_input_set_total_parts(
			in, (guint16)total_parts, NULL);
		qmi_message_loc_inject_xtra_data_input_set_part_number(
			in, (guint16)part_num, NULL);
		qmi_message_loc_inject_xtra_data_input_set_part_data(
			in, data, NULL);
		qmi_client_loc_inject_xtra_data(
			g_loc, in, 10, NULL,
			(GAsyncReadyCallback)xtra_ready, NULL);
		qmi_message_loc_inject_xtra_data_input_unref(in);
	} else {
		QmiMessageLocInjectPredictedOrbitsDataInput *in =
			qmi_message_loc_inject_predicted_orbits_data_input_new();

		qmi_message_loc_inject_predicted_orbits_data_input_set_format_type(
			in, QMI_LOC_PREDICTED_ORBITS_DATA_FORMAT_XTRA, NULL);
		qmi_message_loc_inject_predicted_orbits_data_input_set_total_size(
			in, (guint32)file_len, NULL);
		qmi_message_loc_inject_predicted_orbits_data_input_set_total_parts(
			in, (guint16)total_parts, NULL);
		qmi_message_loc_inject_predicted_orbits_data_input_set_part_number(
			in, (guint16)part_num, NULL);
		qmi_message_loc_inject_predicted_orbits_data_input_set_part_data(
			in, data, NULL);
		qmi_client_loc_inject_predicted_orbits_data(
			g_loc, in, 10, NULL,
			(GAsyncReadyCallback)predicted_ready, NULL);
		qmi_message_loc_inject_predicted_orbits_data_input_unref(in);
	}
	part_resp_done = FALSE;
	part_ind_done = FALSE;
	g_array_unref(data);
}

static void client_ready(QmiDevice *device, GAsyncResult *res,
			 gpointer user_data)
{
	GError *error = NULL;
	QmiClient *client;

	(void)user_data;
	client = qmi_device_allocate_client_finish(device, res, &error);
	if (!client) {
		fail(error ? error->message : "LOC client allocation failed");
		g_clear_error(&error);
		return;
	}
	g_loc = QMI_CLIENT_LOC(client);
	if (use_xtra_msg)
		g_signal_connect(g_loc, "inject-xtra-data",
				 G_CALLBACK(xtra_indication), NULL);
	else
		g_signal_connect(g_loc, "inject-predicted-orbits-data",
				 G_CALLBACK(predicted_indication), NULL);
	part_num = 1;
	send_part();
}

static void device_open_ready(QmiDevice *device, GAsyncResult *res,
			      gpointer user_data)
{
	GError *error = NULL;

	(void)user_data;
	if (!qmi_device_open_finish(device, res, &error)) {
		fail(error ? error->message : "QMI device open failed");
		g_clear_error(&error);
		return;
	}
	qmi_device_allocate_client(device, QMI_SERVICE_LOC, QMI_CID_NONE, 10,
				   NULL, (GAsyncReadyCallback)client_ready,
				   NULL);
}

static void device_new_ready(QrtrNode *node, GAsyncResult *res,
			     gpointer user_data)
{
	GError *error = NULL;
	QmiDevice *device = qmi_device_new_from_node_finish(res, &error);

	(void)node;
	(void)user_data;
	if (!device) {
		fail(error ? error->message : "QMI device open failed");
		g_clear_error(&error);
		return;
	}
	g_device = device;
	qmi_device_open(device, QMI_DEVICE_OPEN_FLAGS_EXPECT_INDICATIONS, 15,
			NULL, (GAsyncReadyCallback)device_open_ready, NULL);
}

static void bus_new_ready(QrtrBus *bus, GAsyncResult *res, gpointer user_data)
{
	GError *error = NULL;
	QrtrBus *b = qrtr_bus_new_finish(res, &error);
	QrtrNode *node;

	(void)bus;
	(void)user_data;
	if (!b) {
		fail(error ? error->message : "QRTR bus failed");
		g_clear_error(&error);
		return;
	}
	g_bus = b;
	node = qrtr_bus_peek_node(b, 0);
	if (!node) {
		fail("QRTR node 0 not found");
		return;
	}
	qmi_device_new_from_node(node, NULL,
				 (GAsyncReadyCallback)device_new_ready, NULL);
}

static gboolean timeout_cb(gpointer user_data)
{
	(void)user_data;
	fail("timed out");
	return G_SOURCE_REMOVE;
}

int main(int argc, char **argv)
{
	const char *path;
	struct stat st;
	ssize_t got;
	size_t off;
	int fd, opt;

	while ((opt = getopt(argc, argv, "m:c:h")) != -1) {
		switch (opt) {
		case 'm':
			if (!strcmp(optarg, "xtra"))
				use_xtra_msg = 1;
			else if (!strcmp(optarg, "predicted"))
				use_xtra_msg = 0;
			else {
				fprintf(stderr, "invalid mode: %s\n", optarg);
				return 2;
			}
			break;
		case 'c':
			chunk_size = (unsigned int)atoi(optarg);
			if (chunk_size < 1)
				chunk_size = 1;
			if (chunk_size > MAX_PART)
				chunk_size = MAX_PART;
			break;
		case 'h':
		default:
			fprintf(stderr,
				"usage: %s [-m predicted|xtra] [-c bytes] <xtra-file>\n",
				argv[0]);
			return opt == 'h' ? 0 : 2;
		}
	}
	if (optind != argc - 1) {
		fprintf(stderr, "usage: %s [-m predicted|xtra] <xtra-file>\n",
			argv[0]);
		return 2;
	}
	path = argv[optind];
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "gkiw-gnss-xtra: open %s: %s\n", path,
			strerror(errno));
		return 1;
	}
	if (fstat(fd, &st) || st.st_size <= 0) {
		fprintf(stderr, "gkiw-gnss-xtra: bad file %s\n", path);
		close(fd);
		return 1;
	}
	file_len = (size_t)st.st_size;
	file_buf = malloc(file_len);
	if (!file_buf) {
		close(fd);
		return 1;
	}
	off = 0;
	while (off < file_len) {
		got = read(fd, file_buf + off, file_len - off);
		if (got <= 0) {
			if (got < 0 && errno == EINTR)
				continue;
			fprintf(stderr, "gkiw-gnss-xtra: read %s: %s\n", path,
				got < 0 ? strerror(errno) : "short read");
			close(fd);
			return 1;
		}
		off += (size_t)got;
	}
	close(fd);

	total_parts = (unsigned int)((file_len + chunk_size - 1) / chunk_size);
	if (total_parts > 65535) {
		fprintf(stderr, "gkiw-gnss-xtra: file too large\n");
		return 1;
	}
	printf("gkiw-gnss-xtra: %s %zu bytes in %u parts\n",
	       use_xtra_msg ? "xtra" : "predicted", file_len, total_parts);
	fflush(stdout);

	loop = g_main_loop_new(NULL, FALSE);
	qrtr_bus_new(1000, NULL, (GAsyncReadyCallback)bus_new_ready, NULL);
	g_timeout_add_seconds(60, timeout_cb, NULL);
	g_main_loop_run(loop);
	return failed ? 1 : 0;
}
