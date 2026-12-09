// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal QMI LOC GNSS client for the gki_world MSM8909 bring-up.
 * Opens qrtr://0, allocates a LOC client, registers the NMEA event,
 * connects the "nmea" signal and starts the engine.
 *
 * Build (armhf sysroot with libqmi-glib/libqrtr-glib/glib dev headers):
 *   arm-linux-gnueabihf-gcc --sysroot=$SYSROOT \
 *     $(pkg-config --cflags qmi-glib qrtr-glib) -O2 -o gkiw-gnss gkiw-gnss.c \
 *     $(pkg-config --libs qmi-glib qrtr-glib) -L$ROOTFS/usr/lib/arm-linux-gnueabihf
 */

#include <stdio.h>
#include <libqmi-glib.h>
#include <libqrtr-glib.h>
#include <gio/gio.h>

static GMainLoop *loop;

static void nmea_cb (QmiClientLoc *client, QmiIndicationLocNmeaOutput *output, gpointer user_data)
{
    const gchar *nmea = NULL;
    if (qmi_indication_loc_nmea_output_get_nmea_string (output, &nmea, NULL) && nmea) {
        g_print ("%s", nmea);
        fflush (stdout);
    }
}

static void start_ready (QmiClientLoc *client, GAsyncResult *res, gpointer user_data)
{
    GError *error = NULL;
    QmiMessageLocStartOutput *out = qmi_client_loc_start_finish (client, res, &error);
    if (!out) {
        g_printerr ("start failed: %s\n", error ? error->message : "unknown");
        g_main_loop_quit (loop);
        return;
    }
    if (!qmi_message_loc_start_output_get_result (out, &error)) {
        g_printerr ("start result: %s\n", error ? error->message : "unknown");
        qmi_message_loc_start_output_unref (out);
        g_main_loop_quit (loop);
        return;
    }
    qmi_message_loc_start_output_unref (out);
    g_print ("LOC started\n");
    fflush (stdout);
}

static void register_events_ready (QmiClientLoc *client, GAsyncResult *res, gpointer user_data)
{
    GError *error = NULL;
    QmiMessageLocRegisterEventsOutput *out = qmi_client_loc_register_events_finish (client, res, &error);
    QmiMessageLocStartInput *input;
    if (!out) {
        g_printerr ("register failed: %s\n", error ? error->message : "unknown");
        g_main_loop_quit (loop);
        return;
    }
    if (!qmi_message_loc_register_events_output_get_result (out, &error)) {
        g_printerr ("register result: %s\n", error ? error->message : "unknown");
        qmi_message_loc_register_events_output_unref (out);
        g_main_loop_quit (loop);
        return;
    }
    qmi_message_loc_register_events_output_unref (out);
    g_print ("NMEA registered\n");
    fflush (stdout);
    g_signal_connect (client, "nmea", G_CALLBACK (nmea_cb), NULL);
    input = qmi_message_loc_start_input_new ();
    qmi_message_loc_start_input_set_session_id (input, 0, NULL);
    qmi_message_loc_start_input_set_intermediate_report_state (input, QMI_LOC_INTERMEDIATE_REPORT_STATE_ENABLE, NULL);
    qmi_message_loc_start_input_set_minimum_interval_between_position_reports (input, 1000, NULL);
    qmi_message_loc_start_input_set_fix_recurrence_type (input, QMI_LOC_FIX_RECURRENCE_TYPE_REQUEST_PERIODIC_FIXES, NULL);
    qmi_client_loc_start (client, input, 10, NULL, (GAsyncReadyCallback) start_ready, NULL);
    qmi_message_loc_start_input_unref (input);
}

static void client_ready (QmiDevice *device, GAsyncResult *res, gpointer user_data)
{
    GError *error = NULL;
    QmiClient *client = qmi_device_allocate_client_finish (device, res, &error);
    QmiMessageLocRegisterEventsInput *re;
    if (!client) {
        g_printerr ("client failed: %s\n", error ? error->message : "unknown");
        g_main_loop_quit (loop);
        return;
    }
    re = qmi_message_loc_register_events_input_new ();
    qmi_message_loc_register_events_input_set_event_registration_mask (re,
        QMI_LOC_EVENT_REGISTRATION_FLAG_NMEA, NULL);
    qmi_client_loc_register_events (QMI_CLIENT_LOC (client), re, 10, NULL,
        (GAsyncReadyCallback) register_events_ready, NULL);
    qmi_message_loc_register_events_input_unref (re);
}

static void device_open_ready (QmiDevice *device, GAsyncResult *res, gpointer user_data)
{
    GError *error = NULL;
    if (!qmi_device_open_finish (device, res, &error)) {
        g_printerr ("open failed: %s\n", error ? error->message : "unknown");
        g_main_loop_quit (loop);
        return;
    }
    qmi_device_allocate_client (device, QMI_SERVICE_LOC, QMI_CID_NONE, 10, NULL, (GAsyncReadyCallback) client_ready, NULL);
}

static void device_new_ready (QrtrNode *node, GAsyncResult *res, gpointer user_data)
{
    GError *error = NULL;
    QmiDevice *device = qmi_device_new_from_node_finish (res, &error);
    if (!device) {
        g_printerr ("device failed: %s\n", error ? error->message : "unknown");
        g_main_loop_quit (loop);
        return;
    }
    qmi_device_open (device, QMI_DEVICE_OPEN_FLAGS_EXPECT_INDICATIONS, 15, NULL, (GAsyncReadyCallback) device_open_ready, NULL);
}

static void bus_new_ready (QrtrBus *bus, GAsyncResult *res, gpointer user_data)
{
    GError *error = NULL;
    QrtrBus *b = qrtr_bus_new_finish (res, &error);
    QrtrNode *node;
    if (!b) {
        g_printerr ("qrtr bus failed: %s\n", error ? error->message : "unknown");
        g_main_loop_quit (loop);
        return;
    }
    node = qrtr_bus_peek_node (b, 0);
    if (!node) {
        g_printerr ("qrtr node 0 not found\n");
        g_main_loop_quit (loop);
        return;
    }
    qmi_device_new_from_node (node, NULL, (GAsyncReadyCallback) device_new_ready, NULL);
}

int main (void)
{
    loop = g_main_loop_new (NULL, FALSE);
    qrtr_bus_new (1000, NULL, (GAsyncReadyCallback) bus_new_ready, NULL);
    g_main_loop_run (loop);
    return 0;
}
