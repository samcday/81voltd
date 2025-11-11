// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (c) 2024, Richard Acayan. All rights reserved.
 */

#include <gio/gio.h>
#include <glib.h>
#include <libmm-glib.h>
#include <libqrtr.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>

#include "qmi_imsd.h"
#include "qvd-modem.h"
#include "qvd-server.h"

#define IMSD_START_CONNECTION 0x20
#define IMSD_STOP_CONNECTION 0x21

#define IMSD_CONNECTION_CHANGED 0x20

enum imsd_address_family {
	IMSD_AF_IPV4 = 0,
	IMSD_AF_IPV6 = 1,
};

enum imsd_profiles {
	IMSD_PROFILES_3GPP2 = 0,
	IMSD_PROFILES_3GPP = 1,
	IMSD_PROFILES_3GPP_3GPP2 = 2,
};

struct _QVDServer {
	GObject parent_instance;

	GSocket *sock;
	GSource *source;
	GHashTable *clients;
	GPtrArray *conns;

	QVDModem *modem;
	gulong modem_sig;

	struct qrtr_packet inpkt;
	struct qrtr_packet outpkt;

	char *inbuf;
	char *outbuf;

	guint16 ind_txn;
};

static void qvd_server_initable_iface_init(GInitableIface *iface);
static gboolean qvd_server_initable_init(GInitable *initable,
					 GCancellable *cancellable,
					 GError **out_err);
static void qvd_server_dispose(GObject *obj);

static gboolean receive_message(GSocket *sock, GIOCondition cond, gpointer data);

static void connection_address_changed(QVDModem *modem,
				       QVDConnection *conn,
				       MMBearerIpFamily ip_type,
				       const gchar *addr,
				       gpointer data);
static const char *ip_family_to_string(MMBearerIpFamily ip_family);

G_DEFINE_TYPE_WITH_CODE(QVDServer, qvd_server, G_TYPE_OBJECT,
			G_IMPLEMENT_INTERFACE(G_TYPE_INITABLE,
					      qvd_server_initable_iface_init))

static void qvd_server_class_init(QVDServerClass *c)
{
	GObjectClass *obj_class = G_OBJECT_CLASS(c);

	obj_class->dispose = qvd_server_dispose;
}

static void qvd_server_initable_iface_init(GInitableIface *iface)
{
	iface->init = qvd_server_initable_init;
}

static void qvd_server_init(QVDServer *self)
{
}

static gboolean qvd_server_initable_init(GInitable *initable,
					 GCancellable *cancellable,
					 GError **out_err)
{
	QVDServer *server = QVD_SERVER(initable);
	GError *err = NULL;
	int fd, ret;

	server->ind_txn = 1;

	server->inbuf = g_malloc(65536);
	server->outbuf = g_malloc(65536);

	fd = qrtr_open(0);
	if (fd == -1) {
		g_set_error(out_err, G_FILE_ERROR, G_FILE_ERROR_FAILED, "QRTR open failed");
		return FALSE;
	}

	server->sock = g_socket_new_from_fd(fd, &err);
	if (server->sock == NULL) {
		g_propagate_error(out_err, err);
		qrtr_close(fd);
		return FALSE;
	}

	server->source = g_socket_create_source(server->sock, G_IO_IN, cancellable);
	g_source_set_callback(server->source, G_SOURCE_FUNC(receive_message), server, NULL);
	g_source_attach(server->source, NULL);

	server->conns = g_ptr_array_new_full(0, g_object_unref);
	server->clients = g_hash_table_new_full(g_int_hash, g_int_equal, g_free, NULL);

	ret = qrtr_new_server(fd, 770, 1, 0);
	if (ret) {
		// NOPUSH
		g_set_error(out_err, G_FILE_ERROR, G_FILE_ERROR_FAILED, "QRTR server publish failed");
		return FALSE;
	}

	return TRUE;
}

static void qvd_server_dispose(GObject *obj)
{
	QVDServer *server = QVD_SERVER(obj);
	GSource *src;

	if (server->clients != NULL)
		g_hash_table_destroy(g_steal_pointer(&server->clients));

	if (server->conns != NULL)
		g_ptr_array_unref(g_steal_pointer(&server->conns));

	if (server->source != NULL) {
		src = g_steal_pointer(&server->source);
		g_source_destroy(src);
		g_source_unref(src);
	}

	if (server->inbuf != NULL)
		g_free(g_steal_pointer(&server->inbuf));

	if (server->outbuf != NULL)
		g_free(g_steal_pointer(&server->outbuf));

	// Close the socket and decrease the modem reference counter.
	g_clear_object(&server->sock);
	g_clear_object(&server->modem);
}

QVDServer *qvd_server_new(QVDModem *modem, GError **out_err)
{
	QVDServer *server;
	GError *err = NULL;

	g_assert(modem != NULL);

	server = g_initable_new(QVD_TYPE_SERVER, NULL, &err, NULL);
	if (err != NULL) {
		g_propagate_error(out_err, err);
		return NULL;
	}

	server->modem = g_object_ref(modem);
	server->modem_sig = g_signal_connect(server->modem, "qvd-connection-address-changed",
					     G_CALLBACK(connection_address_changed), server);

	return server;
}

static int encode_error(unsigned int msg_id, unsigned int txn, guint16 code,
			struct qrtr_packet *outpkt)
{
	struct imsd_no_op_resp resp;

	resp.res.err_status = 1;
	resp.res.err_code = code;

	g_debug("IMSD encode error response: msg=0x%X txn=%u code=%u", msg_id, txn, code);

	return qmi_encode_message(outpkt, QMI_RESPONSE, msg_id, txn, &resp, imsd_no_op_resp_ei);
}

static int process_no_op(unsigned int msg_id,
			 const struct qrtr_packet *inpkt,
			 struct qrtr_packet *outpkt)
{
	struct imsd_no_op_req req;
	struct imsd_no_op_resp resp = {
		.res = { .err_status = 0, .err_code = 0, },
	};
	unsigned int txn;
	int ret;

	ret = qmi_decode_message(&req, &txn, inpkt, QMI_REQUEST, msg_id, imsd_no_op_req_ei);
	if (ret < 0)
		return ret;

	return qmi_encode_message(outpkt, QMI_RESPONSE, msg_id, txn, &resp, imsd_no_op_resp_ei);
}

static void register_connection(QVDServer *server, QVDConnection *conn,
				guint32 connection, guint32 subscription)
{
	guint i;

	for (i = 0; i < server->conns->len; i++) {
		if (server->conns->pdata[i] == NULL) {
			server->conns->pdata[i] = conn;
			break;
		}
	}

	if (i == server->conns->len)
		g_ptr_array_add(server->conns, conn);

	qvd_connection_set_handles(conn, connection, subscription, i);
}

static ssize_t process_start_connection(QVDServer *server,
					const struct qrtr_packet *inpkt,
					struct qrtr_packet *outpkt)
{
	MMBearerIpFamily ip_family;
	QVDConnection *conn;
	struct imsd_start_connection_req req;
	struct imsd_start_connection_resp resp;
	unsigned int txn;
	guint8 local_id;
	gint *client;
	int ret;

	ret = qmi_decode_message(&req, &txn, inpkt, QMI_REQUEST,
				 IMSD_START_CONNECTION,
				 imsd_start_connection_req_ei);
	if (ret < 0) {
		g_printerr("IMSD Start Connection: failed to decode request: %s\n",
			   strerror(-errno));
		return encode_error(IMSD_START_CONNECTION, txn, 1, outpkt);
	}

	g_debug("IMSD Start Connection request: txn=%u conn=%u sub=%u apn='%.*s' raw_family=%u",
		txn, req.connection, req.subscription, req.conn_params.apn_len,
		req.conn_params.apn, req.conn_params.ip_family);

	if (req.conn_params.ip_family == IMSD_AF_IPV4) {
		ip_family = MM_BEARER_IP_FAMILY_IPV4;
	} else if (req.conn_params.ip_family == IMSD_AF_IPV6) {
		ip_family = MM_BEARER_IP_FAMILY_IPV4;
	} else {
		g_printerr("IMSD Start Connection: unknown IP family: %u\n",
			   req.conn_params.ip_family);
		return encode_error(IMSD_START_CONNECTION, txn, 1, outpkt);
	}

	g_info("IMSD Start Connection: APN='%s' family=%s conn=%u sub=%u",
	       req.conn_params.apn, ip_family_to_string(ip_family),
	       req.connection, req.subscription);

	// Register the client for indications.
	client = g_malloc(sizeof(gint));
	*client = (inpkt->node << 16) | inpkt->port;
	g_hash_table_add(server->clients, client);

	conn = qvd_modem_get_connection(server->modem, req.conn_params.apn, ip_family);
	if (conn == NULL) {
		g_printerr("IMSD Start Connection: modem not present\n");
		return encode_error(IMSD_START_CONNECTION, txn, 1, outpkt);
	}

	qvd_connection_connect(conn);
	register_connection(server, conn, req.connection, req.subscription);

	qvd_connection_get_handles(conn, NULL, NULL, &local_id);

	resp.res.err_status = 0;
	resp.res.err_code = 0;
	resp.connection = local_id;
	resp.orig_conn_id = req.connection;
	resp.subscription = req.subscription;

	g_debug("IMSD Start Connection response: txn=%u local_id=%u orig_conn=%u sub=%u",
		txn, resp.connection, resp.orig_conn_id, resp.subscription);

	return qmi_encode_message(outpkt, QMI_RESPONSE, IMSD_START_CONNECTION, txn,
				  &resp, imsd_start_connection_resp_ei);
}

static ssize_t process_stop_connection(QVDServer *server,
				       const struct qrtr_packet *inpkt,
				       struct qrtr_packet *outpkt)
{
	QVDConnection *conn;
	struct imsd_stop_connection_req req;
	struct imsd_stop_connection_resp resp;
	unsigned int txn;
	gint *client;
	int ret;

	ret = qmi_decode_message(&req, &txn, inpkt, QMI_REQUEST,
				 IMSD_STOP_CONNECTION,
				 imsd_stop_connection_req_ei);
	if (ret < 0) {
		g_printerr("IMSD Stop Connection: failed to decode request: %s\n",
			   strerror(-errno));
		return encode_error(IMSD_STOP_CONNECTION, txn, 1, outpkt);
	}

	g_debug("IMSD Stop Connection request: txn=%u conn=%u echo=0x%X",
		txn, req.connection, req.unkecho_01);

	if (req.connection >= server->conns->len
	 || server->conns->pdata[req.connection] == NULL) {
		g_printerr("IMSD Stop Connection: unknown connection ID %u\n",
			   req.connection);
		return encode_error(IMSD_STOP_CONNECTION, txn, 9, outpkt);
	}

	g_info("IMSD Stop Connection: conn=%u", req.connection);

	// Register the client for indications.
	client = g_malloc(sizeof(gint));
	*client = (inpkt->node << 16) | inpkt->port;
	g_hash_table_add(server->clients, client);

	conn = g_steal_pointer(&server->conns->pdata[req.connection]);
	qvd_connection_disconnect(conn);
	g_object_unref(conn);

	resp.res.err_status = 0;
	resp.res.err_code = 0;
	resp.unkfield_FA = 0xFA;
	resp.unkecho_01 = req.unkecho_01;

	g_debug("IMSD Stop Connection response: txn=%u conn=%u echo=0x%X",
		txn, req.connection, resp.unkecho_01);

	return qmi_encode_message(outpkt, QMI_RESPONSE, IMSD_STOP_CONNECTION, txn,
				  &resp, imsd_stop_connection_resp_ei);
}

static int process_message(QVDServer *server,
			   const struct qrtr_packet *inpkt,
			   struct qrtr_packet *outpkt)
{
	unsigned int msg_id;
	ssize_t ret;

	qmi_decode_header(inpkt, &msg_id);

	if (msg_id == IMSD_START_CONNECTION)
		ret = process_start_connection(server, inpkt, outpkt);
	else if (msg_id == IMSD_STOP_CONNECTION)
		ret = process_stop_connection(server, inpkt, outpkt);
	else
		ret = process_no_op(msg_id, inpkt, outpkt);

	if (ret < 0)
		return ret;

	return 0;
}

static gboolean receive_message(GSocket *sock, GIOCondition cond, gpointer data)
{
	QVDServer *server = QVD_SERVER(data);
	struct sockaddr_qrtr peer = { .sq_family = AF_QIPCRTR, };
	gint *client;
	int fd, ret, inlen;

	fd = g_socket_get_fd(sock);

	inlen = qrtr_recvfrom(fd, server->inbuf, 65536, &peer.sq_node, &peer.sq_port);
	if (inlen < 0)
		return TRUE;

	qrtr_decode(&server->inpkt, server->inbuf, inlen, &peer);

	if (server->inpkt.type == QRTR_TYPE_DATA) {
		server->outpkt.data = server->outbuf;
		server->outpkt.data_len = 65536;

		ret = process_message(server, &server->inpkt, &server->outpkt);
		if (ret)
			goto free_addr;

		// The MSG_NOSIGNAL flag is not supported by the QRTR kernel driver.
		qrtr_sendto(fd, peer.sq_node, peer.sq_port,
			    server->outpkt.data, server->outpkt.data_len);
	} else if (server->inpkt.type == QRTR_TYPE_DEL_CLIENT) {
		client = g_malloc(sizeof(gint));
		*client = (server->inpkt.node << 16) | server->inpkt.port;
		g_hash_table_remove(server->clients, client);
		g_free(client);
	}

free_addr:
	return TRUE;
}

static void send_staged_message(gpointer k, gpointer v, gpointer data)
{
	QVDServer *server = QVD_SERVER(data);
	guint *addr = k;
	uint16_t node = *addr >> 16;
	uint16_t port = *addr & 0xFFFF;
	int fd;

	// The MSG_NOSIGNAL flag is not supported by the QRTR kernel driver.
	fd = g_socket_get_fd(server->sock);
	qrtr_sendto(fd, node, port, server->outpkt.data, server->outpkt.data_len);
}

static void connection_address_changed(QVDModem *modem,
				       QVDConnection *conn,
				       MMBearerIpFamily ip_type,
				       const gchar *addr,
				       gpointer data)
{
	QVDServer *server = QVD_SERVER(data);
	struct imsd_connection_changed_ind ind;
	guint32 conn_id, sub_id;
	guint8 local_id;

	g_assert(ip_type == MM_BEARER_IP_FAMILY_IPV4
	      || ip_type == MM_BEARER_IP_FAMILY_IPV6);

	qvd_connection_get_handles(conn, &conn_id, &sub_id, &local_id);

	server->outpkt.data = server->outbuf;
	server->outpkt.data_len = 65536;

	ind.res.err_status = 0;
	ind.connection = local_id;
	ind.orig_conn_id = conn_id;
	ind.subscription = sub_id;

	if (addr != NULL) {
		ind.res.err_code = 0;
		ind.ip_addr_valid = true;

		strncpy(ind.ip_addr.addr, addr, 255);
		ind.ip_addr.addr[255] = '\0';

		if (ip_type == MM_BEARER_IP_FAMILY_IPV4)
			ind.ip_addr.family = IMSD_AF_IPV4;
		else if (ip_type == MM_BEARER_IP_FAMILY_IPV6)
			ind.ip_addr.family = IMSD_AF_IPV6;
	} else {
		ind.res.err_code = 13;
		ind.ip_addr_valid = false;
	}

	if (addr != NULL) {
		g_info("IMSD connection %u (%s) assigned %s",
		       ind.connection, ip_family_to_string(ip_type), ind.ip_addr.addr);
	} else {
		g_info("IMSD connection %u lost address (%s)",
		       ind.connection, ip_family_to_string(ip_type));
	}

	qmi_encode_message(&server->outpkt,
			   QMI_INDICATION, IMSD_CONNECTION_CHANGED, server->ind_txn,
			   &ind, imsd_connection_changed_ind_ei);
	server->ind_txn++;

	g_debug("IMSD Connection Changed indication: conn=%u orig_conn=%u sub=%u txn=%u valid=%d",
		ind.connection, ind.orig_conn_id, ind.subscription,
		server->ind_txn - 1, ind.ip_addr_valid);

	g_hash_table_foreach(server->clients, send_staged_message, server);
}

static const char *ip_family_to_string(MMBearerIpFamily ip_family)
{
	switch (ip_family) {
	case MM_BEARER_IP_FAMILY_IPV4:
		return "IPv4";
	case MM_BEARER_IP_FAMILY_IPV6:
		return "IPv6";
	case MM_BEARER_IP_FAMILY_ANY:
		return "Any";
	default:
		return "Unknown";
	}
}
