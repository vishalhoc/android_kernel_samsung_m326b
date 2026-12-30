/*
 * f_mbim.c -- USB CDC Mobile Broadband Interface Model (MBIM 1.0) gadget driver
 *
 * Self-contained Linux 4.14 configfs gadget function for Windows 11 cxwmbclass.sys
 * and Linux cdc_mbim hosts.
 *
 * Control plane: /dev/mbim_ctrl (misc char device)
 *   - Host SEND_ENCAPSULATED_COMMAND (0x00) -> read()/poll() on /dev/mbim_ctrl
 *   - write() on /dev/mbim_ctrl -> RESPONSE_AVAILABLE notify -> GET_ENCAPSULATED_RESPONSE (0x01)
 *
 * Data plane: mbim0 (ARPHRD_NONE raw-IP net_device)
 *   - Wraps raw IPv4/IPv6 packets inside NTB16 (IPS0) or NTB32 (ips0)
 *   - Default NTB size 61440 bytes (60 KB, strictly < MTK mtu3 GPD_BUF_SIZE=65532)
 *   - Adaptive zero-latency TX aggregator + live stats + full EP0 NTB/MTU negotiation
 *
 * Licensed under GPLv2.
 */

#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/uaccess.h>
#include <linux/netdevice.h>
#include <linux/if_arp.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/skbuff.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <net/checksum.h>
#include <net/ip.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_conntrack_core.h>
#include <net/netfilter/nf_conntrack_zones.h>
#include <linux/usb/cdc.h>
#include <linux/usb/composite.h>
#include <linux/usb/gadget.h>
#include <asm/unaligned.h>

#define MBIM_MAX_CTRL_MSG	4096
#define MBIM_CTRL_QUEUE_LIMIT	32
#define MBIM_NTB_IN_SIZE	61440
#define MBIM_NTB_OUT_SIZE	61440
#define MBIM_NTB_MIN_SIZE	2048
#define MBIM_DEFAULT_MTU	1500
#define MBIM_MAX_DGRAMS		48
#define MBIM_QDEPTH		64	/* v68: 64 (< mtu3 MAX_GPD_NUM=144) eliminates TX requeue stalls */
#define MBIM_DEFAULT_AGG_US	300	/* v68: 300us cuts burst hold timing by >3x vs 1000-2000us */
#define MBIM_BURST_CAP_DGRAMS	16	/* v68: flush smoothly at 16 dgrams (~24KB) instead of 48 (60KB) */
#define MBIM_BURST_CAP_BYTES	24576
#define MBIM_DEFAULT_EXT_VER	0x0400
#define MBIM_MAX_NDP_CHAIN	16

#define MBIM_USB_REQ_RESET_FUNCTION	0x05

struct mbim_ctrl_msg {
	struct list_head	list;
	u16			len;
	u8			data[];
};

struct f_mbim_opts {
	struct usb_function_instance	func_inst;
	struct net_device		*net;
	bool				bound;
	u16				ext_version;
	u32				agg_us;
	u32				max_ntb_size;
	struct mutex			lock;
	int				refcnt;
};

struct f_mbim {
	struct usb_function	func;
	struct kref		ref;
	struct net_device	*net;
	u8			ctrl_id;
	u8			data_id;
	bool			data_active;
	bool			closing;
	bool			is_ntb32;
	u32			ntb_input_size;
	u16			ntb_in_max_dgrams;
	u16			max_dgram_size;
	u16			tx_seq;
	u32			agg_us;
	u32			max_ntb_size;

	/* Live diagnostics (read via configfs stats attr) */
	atomic64_t		stat_tx_ntbs;
	atomic64_t		stat_tx_dgrams;
	atomic64_t		stat_rx_ntbs;
	atomic64_t		stat_rx_dgrams;

	struct usb_ep		*notify_ep;
	struct usb_request	*notify_req;
	bool			notify_busy;
	atomic_t		notify_pending;

	struct usb_ep		*in_ep;
	struct usb_ep		*out_ep;
	struct list_head	tx_reqs;
	struct list_head	rx_reqs;
	spinlock_t		io_lock;

	/* Adaptive zero-latency NTB TX aggregator (protected by io_lock) */
	struct usb_request	*tx_cur;
	u32			tx_cur_count;
	u32			tx_cur_data_end;
	u32			tx_cur_dpe_off[MBIM_MAX_DGRAMS];
	u32			tx_cur_dpe_len[MBIM_MAX_DGRAMS];
	int			tx_in_flight;
	struct hrtimer		tx_timer;

	/* v63.1: non-hardirq queue for MBIM TX fast-path (avoids nf_ct_delete in irq) */
	struct sk_buff_head	fp_tx_q;
	struct work_struct	fp_tx_work;
	/* v67: dedicated ordered HIGHPRI workqueue (strict FIFO, low jitter) */
	struct workqueue_struct	*fp_wq;

	/* /dev/mbim_ctrl control message queues */
	struct miscdevice	misc;
	bool			misc_registered;
	spinlock_t		ctrl_lock;
	wait_queue_head_t	ctrl_wq;
	struct list_head	cmd_queue;
	struct list_head	rsp_queue;
	int			cmd_qlen;
	int			rsp_qlen;
	bool			ctrl_open;
	struct mbim_ctrl_msg	*pending_rsp;
};

static inline struct f_mbim *func_to_mbim(struct usb_function *f)
{
	return container_of(f, struct f_mbim, func);
}

/* Global pointer for single active instance /dev/mbim_ctrl */
static DEFINE_MUTEX(mbim_dev_mutex);
static struct f_mbim __rcu *g_mbim;
static u32 g_mbim_fastpath;
static atomic64_t g_mbim_fp_pkts = ATOMIC64_INIT(0);
static atomic64_t g_mbim_fp_bytes = ATOMIC64_INIT(0);
static atomic64_t g_mbim_fp_tx_pkts = ATOMIC64_INIT(0);
static atomic64_t g_mbim_fp_tx_bytes = ATOMIC64_INIT(0);
static atomic64_t g_mbim_fp_fallback = ATOMIC64_INIT(0);

extern int gnm_ccmni_tx_fastpath(struct sk_buff *skb) __attribute__((weak));

/* v68: refresh conntrack timeout on fast-path packets so active WebSockets,
 * persistent TCP APIs, and UDP/QUIC/audio streams are never killed by expiry.
 */
static inline void gnm_mbim_ct_keepalive(struct nf_conn *ct,
					 struct sk_buff *skb, u8 proto)
{
	unsigned long extra = (proto == IPPROTO_TCP) ?
			      (86400UL * HZ) : (600UL * HZ);

	if ((long)(ct->timeout - nfct_time_stamp) < (long)(extra >> 1))
		nf_ct_refresh(ct, skb, extra);
}

static int gnm_mbim_fastpath_tx(struct sk_buff *skb)
{
	struct iphdr *iph;
	struct nf_conntrack_tuple tuple;
	struct nf_conntrack_tuple_hash *h;
	struct nf_conn *ct;
	const struct nf_conntrack_tuple *reply;
	__be32 old_src, new_src;
	__be16 sport, dport, new_sport;
	u8 old_ttl;
	u32 l4_off, pkt_len;

	if (!READ_ONCE(g_mbim_fastpath) || !gnm_ccmni_tx_fastpath || !skb ||
	    in_irq() || irqs_disabled())
		return -1;
	if (skb_is_nonlinear(skb) || skb_cloned(skb) ||
	    skb_headroom(skb) < 16 ||
	    skb->len < sizeof(struct iphdr) + 8)
		goto fallback;

	iph = (struct iphdr *)skb->data;
	if (iph->version != 4 || iph->ihl != 5 || iph->ttl <= 1 ||
	    (iph->frag_off & htons(IP_MF | IP_OFFSET)) ||
	    iph->saddr != htonl(0x0abc0002U))
		goto fallback;
	if (iph->protocol != IPPROTO_TCP && iph->protocol != IPPROTO_UDP)
		goto fallback;
	pkt_len = ntohs(iph->tot_len);
	l4_off = sizeof(struct iphdr);
	if (pkt_len < l4_off + 8 || pkt_len > skb->len)
		goto fallback;
	if (iph->protocol == IPPROTO_TCP) {
		struct tcphdr *th_chk;

		if (pkt_len < l4_off + sizeof(struct tcphdr))
			goto fallback;
		th_chk = (struct tcphdr *)(skb->data + l4_off);
		if (th_chk->syn || th_chk->fin || th_chk->rst)
			goto fallback;
	}

	sport = *(__be16 *)(skb->data + l4_off);
	dport = *(__be16 *)(skb->data + l4_off + 2);
	memset(&tuple, 0, sizeof(tuple));
	tuple.src.l3num = AF_INET;
	tuple.src.u3.ip = iph->saddr;
	tuple.src.u.all = sport;
	tuple.dst.protonum = iph->protocol;
	tuple.dst.u3.ip = iph->daddr;
	tuple.dst.u.all = dport;

	h = nf_conntrack_find_get(&init_net, &nf_ct_zone_dflt, &tuple);
	if (!h)
		goto fallback;
	if (NF_CT_DIRECTION(h) != IP_CT_DIR_ORIGINAL) {
		nf_ct_put(nf_ct_tuplehash_to_ctrack(h));
		goto fallback;
	}
	ct = nf_ct_tuplehash_to_ctrack(h);
	if (!test_bit(IPS_CONFIRMED_BIT, &ct->status) ||
	    !test_bit(IPS_SRC_NAT_BIT, &ct->status)) {
		nf_ct_put(ct);
		goto fallback;
	}
	reply = &ct->tuplehash[IP_CT_DIR_REPLY].tuple;
	if (reply->src.l3num != AF_INET) {
		nf_ct_put(ct);
		goto fallback;
	}
	new_src = reply->dst.u3.ip;
	new_sport = reply->dst.u.all;
	gnm_mbim_ct_keepalive(ct, skb, iph->protocol);
	nf_ct_put(ct);

	/* Re-check rmnet0 headroom/readiness via dry-run? No: mutate only after checks pass. */
	if (skb->len > pkt_len)
		skb_trim(skb, pkt_len);
	old_ttl = iph->ttl;
	iph->ttl = old_ttl - 1;
	csum_replace2(&iph->check, htons((u16)old_ttl << 8),
		      htons((u16)(old_ttl - 1) << 8));
	old_src = iph->saddr;
	csum_replace4(&iph->check, old_src, new_src);
	iph->saddr = new_src;

	if (iph->protocol == IPPROTO_TCP) {
		struct tcphdr *th = (struct tcphdr *)(skb->data + l4_off);

		inet_proto_csum_replace4(&th->check, skb, old_src, new_src, true);
		if (sport != new_sport) {
			inet_proto_csum_replace2(&th->check, skb, sport, new_sport, false);
			th->source = new_sport;
		}
	} else {
		struct udphdr *uh = (struct udphdr *)(skb->data + l4_off);

		if (uh->check) {
			inet_proto_csum_replace4(&uh->check, skb, old_src, new_src, true);
			if (sport != new_sport)
				inet_proto_csum_replace2(&uh->check, skb, sport, new_sport, false);
		}
		if (sport != new_sport)
			uh->source = new_sport;
	}

	if (gnm_ccmni_tx_fastpath(skb) == 0) {
		atomic64_inc(&g_mbim_fp_tx_pkts);
		atomic64_add(pkt_len, &g_mbim_fp_tx_bytes);
		return 0;
	}
	/* Restore original header if rmnet0 was busy/unavailable */
	iph->ttl = old_ttl;
	csum_replace2(&iph->check, htons((u16)(old_ttl - 1) << 8),
		      htons((u16)old_ttl << 8));
	csum_replace4(&iph->check, new_src, old_src);
	iph->saddr = old_src;
	if (iph->protocol == IPPROTO_TCP) {
		struct tcphdr *th = (struct tcphdr *)(skb->data + l4_off);

		inet_proto_csum_replace4(&th->check, skb, new_src, old_src, true);
		if (sport != new_sport) {
			inet_proto_csum_replace2(&th->check, skb, new_sport, sport, false);
			th->source = sport;
		}
	} else {
		struct udphdr *uh = (struct udphdr *)(skb->data + l4_off);

		if (uh->check) {
			inet_proto_csum_replace4(&uh->check, skb, new_src, old_src, true);
			if (sport != new_sport)
				inet_proto_csum_replace2(&uh->check, skb, new_sport, sport, false);
		}
		if (sport != new_sport)
			uh->source = sport;
	}
fallback:
	atomic64_inc(&g_mbim_fp_fallback);
	return -1;
}

#define MBIM_CLIENT_IP_BE htonl(0x0abc0002U) /* 10.188.0.2 */

/*-------------------------------------------------------------------------*/
/* USB Descriptors (MBIM 1.0 + Extended Functional Descriptor) */

static struct usb_interface_assoc_descriptor mbim_iad_desc = {
	.bLength		= sizeof(mbim_iad_desc),
	.bDescriptorType	= USB_DT_INTERFACE_ASSOCIATION,
	.bFirstInterface	= 0, /* filled in bind() */
	.bInterfaceCount	= 2,
	.bFunctionClass		= USB_CLASS_COMM,
	.bFunctionSubClass	= USB_CDC_SUBCLASS_MBIM,
	.bFunctionProtocol	= USB_CDC_PROTO_NONE,
};

static struct usb_interface_descriptor mbim_ctrl_intf = {
	.bLength		= sizeof(mbim_ctrl_intf),
	.bDescriptorType	= USB_DT_INTERFACE,
	.bAlternateSetting	= 0,
	.bNumEndpoints		= 1,
	.bInterfaceClass	= USB_CLASS_COMM,
	.bInterfaceSubClass	= USB_CDC_SUBCLASS_MBIM,
	.bInterfaceProtocol	= USB_CDC_PROTO_NONE,
};

static struct usb_cdc_header_desc mbim_header_desc = {
	.bLength		= sizeof(mbim_header_desc),
	.bDescriptorType	= USB_DT_CS_INTERFACE,
	.bDescriptorSubType	= USB_CDC_HEADER_TYPE,
	.bcdCDC			= cpu_to_le16(0x0110),
};

static struct usb_cdc_union_desc mbim_union_desc = {
	.bLength		= sizeof(mbim_union_desc),
	.bDescriptorType	= USB_DT_CS_INTERFACE,
	.bDescriptorSubType	= USB_CDC_UNION_TYPE,
};

static struct usb_cdc_mbim_desc mbim_func_desc = {
	.bLength		= sizeof(mbim_func_desc),
	.bDescriptorType	= USB_DT_CS_INTERFACE,
	.bDescriptorSubType	= USB_CDC_MBIM_TYPE,
	.bcdMBIMVersion		= cpu_to_le16(0x0100),
	.wMaxControlMessage	= cpu_to_le16(MBIM_MAX_CTRL_MSG),
	.bNumberFilters		= 16,
	.bMaxFilterSize		= 128,
	.wMaxSegmentSize	= cpu_to_le16(MBIM_DEFAULT_MTU),
	.bmNetworkCapabilities	= 0x20, /* 8-byte packets / standard IP */
};

static struct usb_cdc_mbim_extended_desc mbim_ext_desc = {
	.bLength			= sizeof(mbim_ext_desc),
	.bDescriptorType		= USB_DT_CS_INTERFACE,
	.bDescriptorSubType		= USB_CDC_MBIM_EXTENDED_TYPE,
	.bcdMBIMExtendedVersion		= cpu_to_le16(MBIM_DEFAULT_EXT_VER),
	.bMaxOutstandingCommandMessages	= MBIM_CTRL_QUEUE_LIMIT,
	.wMTU				= cpu_to_le16(MBIM_DEFAULT_MTU),
};

static struct usb_interface_descriptor mbim_data_nop_intf = {
	.bLength		= sizeof(mbim_data_nop_intf),
	.bDescriptorType	= USB_DT_INTERFACE,
	.bAlternateSetting	= 0,
	.bNumEndpoints		= 0,
	.bInterfaceClass	= USB_CLASS_CDC_DATA,
	.bInterfaceSubClass	= 0,
	.bInterfaceProtocol	= USB_CDC_MBIM_PROTO_NTB,
};

static struct usb_interface_descriptor mbim_data_intf = {
	.bLength		= sizeof(mbim_data_intf),
	.bDescriptorType	= USB_DT_INTERFACE,
	.bAlternateSetting	= 1,
	.bNumEndpoints		= 2,
	.bInterfaceClass	= USB_CLASS_CDC_DATA,
	.bInterfaceSubClass	= 0,
	.bInterfaceProtocol	= USB_CDC_MBIM_PROTO_NTB,
};

/* Full-speed endpoints */
static struct usb_endpoint_descriptor mbim_fs_notify_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize		= cpu_to_le16(16),
	.bInterval		= 9,
};

static struct usb_endpoint_descriptor mbim_fs_in_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
};

static struct usb_endpoint_descriptor mbim_fs_out_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_OUT,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
};

static struct usb_descriptor_header *mbim_fs_function[] = {
	(struct usb_descriptor_header *) &mbim_iad_desc,
	(struct usb_descriptor_header *) &mbim_ctrl_intf,
	(struct usb_descriptor_header *) &mbim_header_desc,
	(struct usb_descriptor_header *) &mbim_union_desc,
	(struct usb_descriptor_header *) &mbim_func_desc,
	(struct usb_descriptor_header *) &mbim_ext_desc,
	(struct usb_descriptor_header *) &mbim_fs_notify_desc,
	(struct usb_descriptor_header *) &mbim_data_nop_intf,
	(struct usb_descriptor_header *) &mbim_data_intf,
	(struct usb_descriptor_header *) &mbim_fs_in_desc,
	(struct usb_descriptor_header *) &mbim_fs_out_desc,
	NULL,
};

/* High-speed endpoints */
static struct usb_endpoint_descriptor mbim_hs_notify_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize		= cpu_to_le16(16),
	.bInterval		= 9,
};

static struct usb_endpoint_descriptor mbim_hs_in_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(512),
};

static struct usb_endpoint_descriptor mbim_hs_out_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_OUT,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(512),
};

static struct usb_descriptor_header *mbim_hs_function[] = {
	(struct usb_descriptor_header *) &mbim_iad_desc,
	(struct usb_descriptor_header *) &mbim_ctrl_intf,
	(struct usb_descriptor_header *) &mbim_header_desc,
	(struct usb_descriptor_header *) &mbim_union_desc,
	(struct usb_descriptor_header *) &mbim_func_desc,
	(struct usb_descriptor_header *) &mbim_ext_desc,
	(struct usb_descriptor_header *) &mbim_hs_notify_desc,
	(struct usb_descriptor_header *) &mbim_data_nop_intf,
	(struct usb_descriptor_header *) &mbim_data_intf,
	(struct usb_descriptor_header *) &mbim_hs_in_desc,
	(struct usb_descriptor_header *) &mbim_hs_out_desc,
	NULL,
};

/* Super-speed endpoints */
static struct usb_endpoint_descriptor mbim_ss_notify_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize		= cpu_to_le16(16),
	.bInterval		= 9,
};

static struct usb_ss_ep_comp_descriptor mbim_ss_notify_comp = {
	.bLength		= sizeof(mbim_ss_notify_comp),
	.bDescriptorType	= USB_DT_SS_ENDPOINT_COMP,
	.wBytesPerInterval	= cpu_to_le16(16),
};

static struct usb_endpoint_descriptor mbim_ss_in_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor mbim_ss_bulk_comp = {
	.bLength		= sizeof(mbim_ss_bulk_comp),
	.bDescriptorType	= USB_DT_SS_ENDPOINT_COMP,
	.bMaxBurst		= 4,
};

static struct usb_endpoint_descriptor mbim_ss_out_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_OUT,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(1024),
};

static struct usb_descriptor_header *mbim_ss_function[] = {
	(struct usb_descriptor_header *) &mbim_iad_desc,
	(struct usb_descriptor_header *) &mbim_ctrl_intf,
	(struct usb_descriptor_header *) &mbim_header_desc,
	(struct usb_descriptor_header *) &mbim_union_desc,
	(struct usb_descriptor_header *) &mbim_func_desc,
	(struct usb_descriptor_header *) &mbim_ext_desc,
	(struct usb_descriptor_header *) &mbim_ss_notify_desc,
	(struct usb_descriptor_header *) &mbim_ss_notify_comp,
	(struct usb_descriptor_header *) &mbim_data_nop_intf,
	(struct usb_descriptor_header *) &mbim_data_intf,
	(struct usb_descriptor_header *) &mbim_ss_in_desc,
	(struct usb_descriptor_header *) &mbim_ss_bulk_comp,
	(struct usb_descriptor_header *) &mbim_ss_out_desc,
	(struct usb_descriptor_header *) &mbim_ss_bulk_comp,
	NULL,
};

static struct usb_string mbim_string_defs[] = {
	[0].s = "MBIM Control",
	[1].s = "MBIM Data",
	[2].s = "MBIM Mobile Broadband",
	{ }
};

static struct usb_gadget_strings mbim_string_table = {
	.language = 0x0409,
	.strings  = mbim_string_defs,
};

static struct usb_gadget_strings *mbim_strings[] = {
	&mbim_string_table,
	NULL,
};

/*-------------------------------------------------------------------------*/
/* Control-plane notification & queues */

static void mbim_clear_ctrl_queues(struct f_mbim *mbim)
{
	struct mbim_ctrl_msg *m, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&mbim->ctrl_lock, flags);
	list_for_each_entry_safe(m, tmp, &mbim->cmd_queue, list) {
		list_del(&m->list);
		kfree(m);
	}
	list_for_each_entry_safe(m, tmp, &mbim->rsp_queue, list) {
		list_del(&m->list);
		kfree(m);
	}
	kfree(mbim->pending_rsp);
	mbim->pending_rsp = NULL;
	mbim->cmd_qlen = 0;
	mbim->rsp_qlen = 0;
	atomic_set(&mbim->notify_pending, 0);
	spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
}

static void mbim_do_notify(struct f_mbim *mbim)
{
	struct usb_request *req = mbim->notify_req;
	struct usb_cdc_notification *event;
	unsigned long flags;
	int status;

	if (!req || !mbim->notify_ep || !mbim->notify_ep->enabled)
		return;

	spin_lock_irqsave(&mbim->ctrl_lock, flags);
	if (mbim->closing || mbim->notify_busy || atomic_read(&mbim->notify_pending) <= 0) {
		spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
		return;
	}
	mbim->notify_busy = true;
	atomic_dec(&mbim->notify_pending);
	spin_unlock_irqrestore(&mbim->ctrl_lock, flags);

	event = req->buf;
	event->bmRequestType = USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE;
	event->bNotificationType = USB_CDC_NOTIFY_RESPONSE_AVAILABLE;
	event->wValue = cpu_to_le16(0);
	event->wIndex = cpu_to_le16(mbim->ctrl_id);
	event->wLength = cpu_to_le16(0);
	req->length = sizeof(*event);

	status = usb_ep_queue(mbim->notify_ep, req, GFP_ATOMIC);
	if (status < 0) {
		spin_lock_irqsave(&mbim->ctrl_lock, flags);
		mbim->notify_busy = false;
		spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
	}
}

static void mbim_notify_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_mbim *mbim = req->context;
	unsigned long flags;

	spin_lock_irqsave(&mbim->ctrl_lock, flags);
	mbim->notify_busy = false;
	spin_unlock_irqrestore(&mbim->ctrl_lock, flags);

	if (req->status == 0 && atomic_read(&mbim->notify_pending) > 0)
		mbim_do_notify(mbim);
}

static void mbim_ep0_cmd_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_mbim *mbim = req->context;
	struct mbim_ctrl_msg *msg;
	unsigned long flags;

	if (req->status != 0 || req->actual == 0 || req->actual > MBIM_MAX_CTRL_MSG)
		return;

	spin_lock_irqsave(&mbim->ctrl_lock, flags);
	if (mbim->closing) {
		spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
		return;
	}
	spin_unlock_irqrestore(&mbim->ctrl_lock, flags);

	msg = kmalloc(sizeof(*msg) + req->actual, GFP_ATOMIC);
	if (!msg)
		return;
	msg->len = req->actual;
	memcpy(msg->data, req->buf, req->actual);

	spin_lock_irqsave(&mbim->ctrl_lock, flags);
	if (mbim->cmd_qlen >= MBIM_CTRL_QUEUE_LIMIT) {
		struct mbim_ctrl_msg *old = list_first_entry(&mbim->cmd_queue,
							     struct mbim_ctrl_msg, list);
		list_del(&old->list);
		kfree(old);
		mbim->cmd_qlen--;
	}
	list_add_tail(&msg->list, &mbim->cmd_queue);
	mbim->cmd_qlen++;
	spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
	wake_up_interruptible(&mbim->ctrl_wq);
}

static void mbim_ep0_set_ntb_size_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_mbim *mbim = req->context;
	u32 sz;
	u16 max_d = MBIM_MAX_DGRAMS;

	if (req->status != 0 || req->actual < 4)
		return;
	sz = get_unaligned_le32(req->buf);
	if (sz < MBIM_NTB_MIN_SIZE)
		sz = MBIM_NTB_MIN_SIZE;
	if (sz > mbim->max_ntb_size)
		sz = mbim->max_ntb_size;
	if (req->actual >= 8) {
		u16 d = get_unaligned_le16((u8 *)req->buf + 4);
		if (d > 0 && d < MBIM_MAX_DGRAMS)
			max_d = d;
	}
	mbim->ntb_input_size = sz;
	mbim->ntb_in_max_dgrams = max_d;
	pr_info("f_mbim: SET_NTB_INPUT_SIZE -> %u bytes (max_dgrams=%u)\n", sz, max_d);
}

static void mbim_ep0_set_dgram_size_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_mbim *mbim = req->context;
	u16 mtu;

	if (req->status != 0 || req->actual < 2)
		return;
	mtu = get_unaligned_le16(req->buf);
	if (mtu < 576)
		mtu = 576;
	if (mtu > MBIM_DEFAULT_MTU)
		mtu = MBIM_DEFAULT_MTU;
	mbim->max_dgram_size = mtu;
	pr_info("f_mbim: SET_MAX_DATAGRAM_SIZE -> %u\n", mtu);
}

static void mbim_ep0_rsp_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_mbim *mbim = req->context;
	unsigned long flags;

	spin_lock_irqsave(&mbim->ctrl_lock, flags);
	kfree(mbim->pending_rsp);
	mbim->pending_rsp = NULL;
	spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
}

/*-------------------------------------------------------------------------*/
/* /dev/mbim_ctrl file operations */

static void mbim_kfree_release(struct kref *kref)
{
	struct f_mbim *mbim = container_of(kref, struct f_mbim, ref);

	mbim_clear_ctrl_queues(mbim);
	kfree(mbim);
}

static inline void mbim_put(struct f_mbim *mbim)
{
	if (mbim)
		kref_put(&mbim->ref, mbim_kfree_release);
}

static int mbim_ctrl_open(struct inode *inode, struct file *file)
{
	int ret = 0;

	mutex_lock(&mbim_dev_mutex);
	if (!g_mbim || g_mbim->closing) {
		ret = -ENODEV;
	} else if (g_mbim->ctrl_open) {
		ret = -EBUSY;
	} else {
		kref_get(&g_mbim->ref);
		g_mbim->ctrl_open = true;
		file->private_data = g_mbim;
	}
	mutex_unlock(&mbim_dev_mutex);
	return ret;
}

static int mbim_ctrl_release(struct inode *inode, struct file *file)
{
	struct f_mbim *mbim = file->private_data;

	if (!mbim)
		return 0;
	file->private_data = NULL;

	mutex_lock(&mbim_dev_mutex);
	mbim->ctrl_open = false;
	mbim_clear_ctrl_queues(mbim);
	mutex_unlock(&mbim_dev_mutex);
	mbim_put(mbim);
	return 0;
}

static ssize_t mbim_ctrl_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	struct f_mbim *mbim = file->private_data;
	struct mbim_ctrl_msg *msg = NULL;
	unsigned long flags;
	ssize_t ret;

	if (!mbim)
		return -ENODEV;

	for (;;) {
		spin_lock_irqsave(&mbim->ctrl_lock, flags);
		if (mbim->closing) {
			spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
			return 0; /* EOF on gadget unbind/mode switch */
		}
		if (!list_empty(&mbim->cmd_queue)) {
			msg = list_first_entry(&mbim->cmd_queue,
					       struct mbim_ctrl_msg, list);
			list_del_init(&msg->list);
			mbim->cmd_qlen--;
			spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
			break;
		}
		spin_unlock_irqrestore(&mbim->ctrl_lock, flags);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(mbim->ctrl_wq,
					       mbim->closing ||
					       !list_empty(&mbim->cmd_queue));
		if (ret)
			return ret;
	}

	if (count < msg->len) {
		kfree(msg);
		return -EMSGSIZE;
	}
	if (copy_to_user(buf, msg->data, msg->len)) {
		kfree(msg);
		return -EFAULT;
	}
	ret = msg->len;
	kfree(msg);
	return ret;
}

static ssize_t mbim_ctrl_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	struct f_mbim *mbim = file->private_data;
	struct mbim_ctrl_msg *msg;
	unsigned long flags;

	if (!mbim)
		return -ENODEV;
	if (count == 0 || count > MBIM_MAX_CTRL_MSG)
		return -EINVAL;

	msg = kmalloc(sizeof(*msg) + count, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	msg->len = count;
	if (copy_from_user(msg->data, buf, count)) {
		kfree(msg);
		return -EFAULT;
	}

	spin_lock_irqsave(&mbim->ctrl_lock, flags);
	if (mbim->closing) {
		spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
		kfree(msg);
		return -ENODEV;
	}
	if (mbim->rsp_qlen >= MBIM_CTRL_QUEUE_LIMIT) {
		struct mbim_ctrl_msg *old = list_first_entry(&mbim->rsp_queue,
							     struct mbim_ctrl_msg, list);
		list_del(&old->list);
		kfree(old);
		mbim->rsp_qlen--;
	}
	list_add_tail(&msg->list, &mbim->rsp_queue);
	mbim->rsp_qlen++;
	atomic_inc(&mbim->notify_pending);
	spin_unlock_irqrestore(&mbim->ctrl_lock, flags);

	mbim_do_notify(mbim);
	return count;
}

static unsigned int mbim_ctrl_poll(struct file *file, poll_table *wait)
{
	struct f_mbim *mbim = file->private_data;
	unsigned int mask = POLLOUT | POLLWRNORM;
	unsigned long flags;

	if (!mbim)
		return POLLERR;
	poll_wait(file, &mbim->ctrl_wq, wait);
	spin_lock_irqsave(&mbim->ctrl_lock, flags);
	if (mbim->closing)
		mask = POLLHUP | POLLERR;
	else if (!list_empty(&mbim->cmd_queue))
		mask |= POLLIN | POLLRDNORM;
	spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
	return mask;
}

static const struct file_operations mbim_ctrl_fops = {
	.owner		= THIS_MODULE,
	.open		= mbim_ctrl_open,
	.release	= mbim_ctrl_release,
	.read		= mbim_ctrl_read,
	.write		= mbim_ctrl_write,
	.poll		= mbim_ctrl_poll,
	.llseek		= noop_llseek,
};

/*-------------------------------------------------------------------------*/
/* Data-plane NTB16 / NTB32 wrap & unwrap (raw IPv4/IPv6 IPS0/ips0) */

static void mbim_rx_complete(struct usb_ep *ep, struct usb_request *req);
static void mbim_tx_complete(struct usb_ep *ep, struct usb_request *req);

static void mbim_parse_ntb(struct f_mbim *mbim, const u8 *buf, u32 len)
{
	struct net_device *net = mbim->net;
	u32 sig, block_len, ndp_off, loop_guard = 0;

	if (len < sizeof(struct usb_cdc_ncm_nth16))
		return;
	sig = get_unaligned_le32(buf);
	atomic64_inc(&mbim->stat_rx_ntbs);

	if (sig == USB_CDC_NCM_NTH16_SIGN) {
		const struct usb_cdc_ncm_nth16 *nth = (const void *)buf;
		const struct usb_cdc_ncm_ndp16 *ndp;
		u16 ndp_len, dpe_cnt, i;

		block_len = le16_to_cpu(nth->wBlockLength);
		ndp_off = le16_to_cpu(nth->wNdpIndex);
		if (block_len > len || block_len == 0)
			block_len = len;

		while (ndp_off && ndp_off + sizeof(*ndp) <= block_len &&
		       ++loop_guard <= MBIM_MAX_NDP_CHAIN) {
			ndp = (const void *)(buf + ndp_off);
			if ((le32_to_cpu(ndp->dwSignature) & 0x00ffffff) !=
			    USB_CDC_MBIM_NDP16_IPS_SIGN)
				break;
			ndp_len = le16_to_cpu(ndp->wLength);
			if (ndp_len < sizeof(*ndp) || ndp_off + ndp_len > block_len)
				break;
			dpe_cnt = (ndp_len - sizeof(*ndp)) / sizeof(struct usb_cdc_ncm_dpe16);
			for (i = 0; i < dpe_cnt; i++) {
				u16 idx = le16_to_cpu(ndp->dpe16[i].wDatagramIndex);
				u16 dlen = le16_to_cpu(ndp->dpe16[i].wDatagramLength);
				struct sk_buff *skb;
				u8 ver;

				if (!idx || !dlen)
					break;
				if ((u32)idx + dlen > block_len) {
					net->stats.rx_errors++;
					break;
				}
				skb = netdev_alloc_skb(net, dlen + 32);
				if (!skb) {
					net->stats.rx_dropped++;
					continue;
				}
				skb_reserve(skb, 32);
				skb_put_data(skb, buf + idx, dlen);
				ver = skb->data[0] >> 4;
				if (ver == 4)
					skb->protocol = htons(ETH_P_IP);
				else if (ver == 6)
					skb->protocol = htons(ETH_P_IPV6);
				else {
					dev_kfree_skb_any(skb);
					net->stats.rx_errors++;
					continue;
				}
				skb_reset_mac_header(skb);
				net->stats.rx_packets++;
				net->stats.rx_bytes += dlen;
				atomic64_inc(&mbim->stat_rx_dgrams);
				if (READ_ONCE(g_mbim_fastpath) &&
				    (ver == 4 || !skb_queue_empty(&mbim->fp_tx_q)) &&
				    mbim->fp_wq &&
				    skb_queue_len(&mbim->fp_tx_q) < 4096) {
					skb_queue_tail(&mbim->fp_tx_q, skb);
					queue_work(mbim->fp_wq, &mbim->fp_tx_work);
					continue;
				}
				netif_rx(skb);
			}
			ndp_off = le16_to_cpu(ndp->wNextNdpIndex);
		}
	} else if (sig == USB_CDC_NCM_NTH32_SIGN && len >= sizeof(struct usb_cdc_ncm_nth32)) {
		const struct usb_cdc_ncm_nth32 *nth = (const void *)buf;
		const struct usb_cdc_ncm_ndp32 *ndp;
		u16 ndp_len, dpe_cnt, i;

		block_len = le32_to_cpu(nth->dwBlockLength);
		ndp_off = le32_to_cpu(nth->dwNdpIndex);
		if (block_len > len || block_len == 0)
			block_len = len;

		while (ndp_off && ndp_off + sizeof(*ndp) <= block_len &&
		       ++loop_guard <= MBIM_MAX_NDP_CHAIN) {
			ndp = (const void *)(buf + ndp_off);
			if ((le32_to_cpu(ndp->dwSignature) & 0x00ffffff) !=
			    USB_CDC_MBIM_NDP32_IPS_SIGN)
				break;
			ndp_len = le16_to_cpu(ndp->wLength);
			if (ndp_len < sizeof(*ndp) || ndp_off + ndp_len > block_len)
				break;
			dpe_cnt = (ndp_len - sizeof(*ndp)) / sizeof(struct usb_cdc_ncm_dpe32);
			for (i = 0; i < dpe_cnt; i++) {
				u32 idx = le32_to_cpu(ndp->dpe32[i].dwDatagramIndex);
				u32 dlen = le32_to_cpu(ndp->dpe32[i].dwDatagramLength);
				struct sk_buff *skb;
				u8 ver;

				if (!idx || !dlen)
					break;
				if (idx > block_len || dlen > block_len - idx) {
					net->stats.rx_errors++;
					break;
				}
				skb = netdev_alloc_skb(net, dlen + 32);
				if (!skb) {
					net->stats.rx_dropped++;
					continue;
				}
				skb_reserve(skb, 32);
				skb_put_data(skb, buf + idx, dlen);
				ver = skb->data[0] >> 4;
				if (ver == 4)
					skb->protocol = htons(ETH_P_IP);
				else if (ver == 6)
					skb->protocol = htons(ETH_P_IPV6);
				else {
					dev_kfree_skb_any(skb);
					net->stats.rx_errors++;
					continue;
				}
				skb_reset_mac_header(skb);
				net->stats.rx_packets++;
				net->stats.rx_bytes += dlen;
				atomic64_inc(&mbim->stat_rx_dgrams);
				if (READ_ONCE(g_mbim_fastpath) &&
				    (ver == 4 || !skb_queue_empty(&mbim->fp_tx_q)) &&
				    mbim->fp_wq &&
				    skb_queue_len(&mbim->fp_tx_q) < 4096) {
					skb_queue_tail(&mbim->fp_tx_q, skb);
					queue_work(mbim->fp_wq, &mbim->fp_tx_work);
					continue;
				}
				netif_rx(skb);
			}
			ndp_off = le32_to_cpu(ndp->dwNextNdpIndex);
		}
	} else {
		net->stats.rx_errors++;
	}
}

static void mbim_fp_tx_worker(struct work_struct *work)
{
	struct f_mbim *mbim = container_of(work, struct f_mbim, fp_tx_work);
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&mbim->fp_tx_q)) != NULL) {
		if (skb->protocol == htons(ETH_P_IP) &&
		    gnm_mbim_fastpath_tx(skb) == 0)
			continue;
		/* v67.1: deliver synchronously on ordered HIGHPRI worker so
		 * cross-CPU softnet_data backlogs never reorder music/RT packets.
		 */
		local_bh_disable();
		netif_receive_skb(skb);
		local_bh_enable();
	}
}

static void mbim_rx_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_mbim *mbim = req->context;
	unsigned long flags;

	if (req->status == 0 && req->actual > 0 && mbim->data_active)
		mbim_parse_ntb(mbim, req->buf, req->actual);

	if (mbim->data_active && ep->enabled && req->status != -ESHUTDOWN) {
		req->length = MBIM_NTB_OUT_SIZE;
		if (usb_ep_queue(ep, req, GFP_ATOMIC) == 0)
			return;
	}

	spin_lock_irqsave(&mbim->io_lock, flags);
	list_add_tail(&req->list, &mbim->rx_reqs);
	spin_unlock_irqrestore(&mbim->io_lock, flags);
}

static u32 mbim_tx_data_start(bool is_ntb32)
{
	u32 ndp_off, ndp_sz;

	if (is_ntb32) {
		ndp_off = ALIGN(sizeof(struct usb_cdc_ncm_nth32), 4);
		ndp_sz = sizeof(struct usb_cdc_ncm_ndp32) +
			 (MBIM_MAX_DGRAMS + 1) * sizeof(struct usb_cdc_ncm_dpe32);
	} else {
		ndp_off = ALIGN(sizeof(struct usb_cdc_ncm_nth16), 4);
		ndp_sz = sizeof(struct usb_cdc_ncm_ndp16) +
			 (MBIM_MAX_DGRAMS + 1) * sizeof(struct usb_cdc_ncm_dpe16);
	}
	return ALIGN(ndp_off + ndp_sz, 4);
}

/* Must be called with io_lock held. Finalizes tx_cur and returns it to queue. */
static struct usb_request *mbim_tx_detach_locked(struct f_mbim *mbim, u32 *out_len)
{
	struct usb_request *req = mbim->tx_cur;
	u8 *buf;
	u32 cnt, total, ndp_off, i;

	if (!req || mbim->tx_cur_count == 0)
		return NULL;

	buf = req->buf;
	cnt = mbim->tx_cur_count;
	total = mbim->tx_cur_data_end;

	if (mbim->is_ntb32) {
		struct usb_cdc_ncm_nth32 *nth = (void *)buf;
		struct usb_cdc_ncm_ndp32 *ndp;

		ndp_off = ALIGN(sizeof(*nth), 4);
		nth->dwSignature = cpu_to_le32(USB_CDC_NCM_NTH32_SIGN);
		nth->wHeaderLength = cpu_to_le16(sizeof(*nth));
		nth->wSequence = cpu_to_le16(mbim->tx_seq++);
		nth->dwBlockLength = cpu_to_le32(total);
		nth->dwNdpIndex = cpu_to_le32(ndp_off);

		ndp = (void *)(buf + ndp_off);
		ndp->dwSignature = cpu_to_le32(USB_CDC_MBIM_NDP32_IPS_SIGN);
		ndp->wLength = cpu_to_le16(sizeof(*ndp) +
					   (cnt + 1) * sizeof(struct usb_cdc_ncm_dpe32));
		ndp->dwNextNdpIndex = 0;
		for (i = 0; i < cnt; i++) {
			ndp->dpe32[i].dwDatagramIndex = cpu_to_le32(mbim->tx_cur_dpe_off[i]);
			ndp->dpe32[i].dwDatagramLength = cpu_to_le32(mbim->tx_cur_dpe_len[i]);
		}
		ndp->dpe32[cnt].dwDatagramIndex = 0;
		ndp->dpe32[cnt].dwDatagramLength = 0;
	} else {
		struct usb_cdc_ncm_nth16 *nth = (void *)buf;
		struct usb_cdc_ncm_ndp16 *ndp;

		ndp_off = ALIGN(sizeof(*nth), 4);
		nth->dwSignature = cpu_to_le32(USB_CDC_NCM_NTH16_SIGN);
		nth->wHeaderLength = cpu_to_le16(sizeof(*nth));
		nth->wSequence = cpu_to_le16(mbim->tx_seq++);
		nth->wBlockLength = cpu_to_le16(total);
		nth->wNdpIndex = cpu_to_le16(ndp_off);

		ndp = (void *)(buf + ndp_off);
		ndp->dwSignature = cpu_to_le32(USB_CDC_MBIM_NDP16_IPS_SIGN);
		ndp->wLength = cpu_to_le16(sizeof(*ndp) +
					   (cnt + 1) * sizeof(struct usb_cdc_ncm_dpe16));
		ndp->wNextNdpIndex = 0;
		for (i = 0; i < cnt; i++) {
			ndp->dpe16[i].wDatagramIndex = cpu_to_le16(mbim->tx_cur_dpe_off[i]);
			ndp->dpe16[i].wDatagramLength = cpu_to_le16(mbim->tx_cur_dpe_len[i]);
		}
		ndp->dpe16[cnt].wDatagramIndex = 0;
		ndp->dpe16[cnt].wDatagramLength = 0;
	}

	mbim->tx_cur = NULL;
	mbim->tx_cur_count = 0;
	mbim->tx_cur_data_end = 0;
	mbim->tx_in_flight++;
	atomic64_inc(&mbim->stat_tx_ntbs);
	atomic64_add(cnt, &mbim->stat_tx_dgrams);
	*out_len = total;
	return req;
}

static void mbim_tx_submit(struct f_mbim *mbim, struct usb_request *req, u32 total)
{
	unsigned long flags;
	int status;

	if (!req)
		return;

	req->length = total;
	req->zero = (total % mbim->in_ep->maxpacket) == 0;
	if (!mbim->data_active || mbim->closing || !mbim->in_ep || !mbim->in_ep->enabled) {
		spin_lock_irqsave(&mbim->io_lock, flags);
		if (mbim->tx_in_flight > 0)
			mbim->tx_in_flight--;
		list_add_tail(&req->list, &mbim->tx_reqs);
		spin_unlock_irqrestore(&mbim->io_lock, flags);
		return;
	}

	status = usb_ep_queue(mbim->in_ep, req, GFP_ATOMIC);
	if (status < 0) {
		mbim->net->stats.tx_errors++;
		spin_lock_irqsave(&mbim->io_lock, flags);
		if (mbim->tx_in_flight > 0)
			mbim->tx_in_flight--;
		list_add_tail(&req->list, &mbim->tx_reqs);
		if (mbim->data_active)
			netif_wake_queue(mbim->net);
		spin_unlock_irqrestore(&mbim->io_lock, flags);
	}
}

static enum hrtimer_restart mbim_tx_timer_fn(struct hrtimer *timer)
{
	struct f_mbim *mbim = container_of(timer, struct f_mbim, tx_timer);
	struct usb_request *req = NULL;
	u32 total = 0;
	unsigned long flags;

	spin_lock_irqsave(&mbim->io_lock, flags);
	if (mbim->data_active && !mbim->closing && mbim->tx_cur && mbim->tx_cur_count > 0)
		req = mbim_tx_detach_locked(mbim, &total);
	spin_unlock_irqrestore(&mbim->io_lock, flags);

	if (req)
		mbim_tx_submit(mbim, req, total);
	return HRTIMER_NORESTART;
}

static void mbim_tx_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_mbim *mbim = req->context;
	struct usb_request *flush_req = NULL;
	u32 flush_len = 0;
	unsigned long flags;

	if (req->status != 0 && req->status != -ESHUTDOWN && req->status != -ECONNRESET)
		mbim->net->stats.tx_errors++;

	spin_lock_irqsave(&mbim->io_lock, flags);
	if (mbim->tx_in_flight > 0)
		mbim->tx_in_flight--;
	list_add_tail(&req->list, &mbim->tx_reqs);
	if (mbim->data_active && !mbim->closing) {
		/* Flush queued NTB immediately when pipe drains for zero idle latency */
		if (mbim->tx_in_flight == 0 && mbim->tx_cur && mbim->tx_cur_count > 0) {
			hrtimer_try_to_cancel(&mbim->tx_timer);
			flush_req = mbim_tx_detach_locked(mbim, &flush_len);
		}
		netif_wake_queue(mbim->net);
	}
	spin_unlock_irqrestore(&mbim->io_lock, flags);

	if (flush_req)
		mbim_tx_submit(mbim, flush_req, flush_len);
}

/* v67: classify real-time / music broadcast / streaming / VoIP / gaming raw-IP packets */
static inline bool mbim_is_dscp_rt(u8 dscp)
{
	return dscp == 46 || dscp == 44 || dscp == 40 || dscp == 48 ||
	       dscp == 32 || dscp == 34 || dscp == 36 || dscp == 38;
}

static bool mbim_is_realtime_skb(const struct sk_buff *skb)
{
	u8 ver;

	if (!skb || skb->len < 256)
		return true;
	ver = skb->data[0] >> 4;
	if (ver == 4 && skb->len >= sizeof(struct iphdr)) {
		const struct iphdr *iph = (const struct iphdr *)skb->data;

		if (iph->ihl < 5)
			return false;
		if (mbim_is_dscp_rt(iph->tos >> 2))
			return true;
		if (iph->protocol == IPPROTO_ICMP)
			return true;
		if (iph->protocol == IPPROTO_UDP && skb->len <= 512)
			return true;
		if (iph->protocol == IPPROTO_TCP &&
		    skb->len >= (iph->ihl << 2) + sizeof(struct tcphdr)) {
			const struct tcphdr *th = (const struct tcphdr *)(skb->data + (iph->ihl << 2));

			if (th->syn || th->fin || th->rst)
				return true;
		}
	} else if (ver == 6 && skb->len >= sizeof(struct ipv6hdr)) {
		const struct ipv6hdr *ip6 = (const struct ipv6hdr *)skb->data;
		u8 tc = (u8)((ip6->priority << 4) | (ip6->flow_lbl[0] >> 4));

		if (mbim_is_dscp_rt(tc >> 2))
			return true;
		if (ip6->nexthdr == IPPROTO_ICMPV6)
			return true;
		if (ip6->nexthdr == IPPROTO_UDP && skb->len <= 512)
			return true;
	}
	return false;
}

static netdev_tx_t mbim_net_xmit(struct sk_buff *skb, struct net_device *net)
{
	struct f_mbim **priv = netdev_priv(net);
	struct f_mbim *mbim = *priv;
	struct usb_request *flush_req = NULL;
	u32 flush_len = 0;
	u32 data_start, put_off, max_ntb, agg_us;
	u16 max_dgrams;
	unsigned long flags;
	bool is_rt;

	if (!mbim || !mbim->data_active || mbim->closing || !mbim->in_ep || !mbim->in_ep->enabled) {
		net->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	data_start = mbim_tx_data_start(mbim->is_ntb32);
	max_ntb = min_t(u32, mbim->ntb_input_size, mbim->max_ntb_size);
	max_dgrams = mbim->ntb_in_max_dgrams ? min_t(u16, mbim->ntb_in_max_dgrams, MBIM_MAX_DGRAMS) : MBIM_MAX_DGRAMS;
	if (skb->len == 0 || skb->len > max_ntb - data_start - 4) {
		net->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	is_rt = mbim_is_realtime_skb(skb);

	spin_lock_irqsave(&mbim->io_lock, flags);
	/* Flush current NTB if this datagram won't fit or reached max datagrams */
	if (mbim->tx_cur) {
		put_off = ALIGN(mbim->tx_cur_data_end, 4);
		if (mbim->tx_cur_count >= max_dgrams || put_off + skb->len > max_ntb) {
			flush_req = mbim_tx_detach_locked(mbim, &flush_len);
			hrtimer_try_to_cancel(&mbim->tx_timer);
		}
	}

	if (!mbim->tx_cur) {
		if (list_empty(&mbim->tx_reqs)) {
			netif_stop_queue(net);
			spin_unlock_irqrestore(&mbim->io_lock, flags);
			if (flush_req)
				mbim_tx_submit(mbim, flush_req, flush_len);
			return NETDEV_TX_BUSY;
		}
		mbim->tx_cur = list_first_entry(&mbim->tx_reqs, struct usb_request, list);
		list_del(&mbim->tx_cur->list);
		mbim->tx_cur_count = 0;
		mbim->tx_cur_data_end = data_start;
	}

	put_off = ALIGN(mbim->tx_cur_data_end, 4);
	skb_copy_bits(skb, 0, (u8 *)mbim->tx_cur->buf + put_off, skb->len);
	mbim->tx_cur_dpe_off[mbim->tx_cur_count] = put_off;
	mbim->tx_cur_dpe_len[mbim->tx_cur_count] = skb->len;
	mbim->tx_cur_count++;
	mbim->tx_cur_data_end = put_off + skb->len;
	net->stats.tx_packets++;
	net->stats.tx_bytes += skb->len;

	agg_us = mbim->agg_us;
	if (!flush_req) {
		/* v67/v68: Zero-latency FIFO flush for idle pipe, agg=0, RT/DSCP/music,
		 * small UDP/RTP/VoIP, ICMP, TCP control, OR smooth anti-burst cap (16 dgrams / 24KB).
		 */
		if (mbim->tx_in_flight == 0 || agg_us == 0 || is_rt ||
		    mbim->tx_cur_count >= max_dgrams ||
		    mbim->tx_cur_count >= MBIM_BURST_CAP_DGRAMS ||
		    mbim->tx_cur_data_end >= MBIM_BURST_CAP_BYTES ||
		    ALIGN(mbim->tx_cur_data_end, 4) + MBIM_DEFAULT_MTU > max_ntb) {
			hrtimer_try_to_cancel(&mbim->tx_timer);
			flush_req = mbim_tx_detach_locked(mbim, &flush_len);
		} else if (mbim->tx_cur_count == 1) {
			hrtimer_start(&mbim->tx_timer, ns_to_ktime((u64)agg_us * 1000ULL),
				      HRTIMER_MODE_REL);
		}
	} else if (is_rt && mbim->tx_cur_count == 1) {
		hrtimer_start(&mbim->tx_timer,
			      ns_to_ktime((u64)min_t(u32, agg_us, 100) * 1000ULL),
			      HRTIMER_MODE_REL);
	}
	if (list_empty(&mbim->tx_reqs) && !mbim->tx_cur)
		netif_stop_queue(net);
	spin_unlock_irqrestore(&mbim->io_lock, flags);

	dev_kfree_skb_any(skb);
	if (flush_req)
		mbim_tx_submit(mbim, flush_req, flush_len);
	return NETDEV_TX_OK;
}

static int mbim_net_open(struct net_device *net)
{
	struct f_mbim **priv = netdev_priv(net);
	struct f_mbim *mbim = *priv;

	if (mbim && mbim->data_active)
		netif_start_queue(net);
	return 0;
}

static int mbim_net_stop(struct net_device *net)
{
	netif_stop_queue(net);
	return 0;
}

/*
 * Optional zero-netfilter raw-IP fast-path called directly from MediaTek
 * ccmni_rx_list_push() for rmnet0 (ccmni_idx == 0). Default OFF (0).
 * Only accelerates confirmed IPv4 SNAT TCP/UDP reply packets destined for
 * the MBIM client (10.188.0.2); everything else falls back untouched.
 */
int gnm_mbim_fastpath_rx(struct sk_buff *skb)
{
	struct f_mbim *mbim;
	struct iphdr *iph;
	struct nf_conntrack_tuple tuple;
	struct nf_conntrack_tuple_hash *h;
	struct nf_conn *ct;
	const struct nf_conntrack_tuple *orig;
	__be32 old_dst, new_dst;
	__be16 sport, dport, new_dport;
	u8 old_ttl;
	u32 l4_off, pkt_len;
	unsigned long flags;
	bool tx_full;

	if (!READ_ONCE(g_mbim_fastpath) || !skb)
		return -1;
	rcu_read_lock_bh();
	mbim = rcu_dereference(g_mbim);
	if (!mbim || READ_ONCE(mbim->closing) || !READ_ONCE(mbim->data_active) ||
	    !mbim->net || !netif_running(mbim->net) ||
	    !mbim->in_ep || !mbim->in_ep->enabled)
		goto fallback_unlock;
	if (skb_is_nonlinear(skb) || skb_cloned(skb) ||
	    skb->len < sizeof(struct iphdr) + 8)
		goto fallback_unlock;

	iph = (struct iphdr *)skb->data;
	if (iph->version != 4 || iph->ihl != 5 || iph->ttl <= 1 ||
	    (iph->frag_off & htons(IP_MF | IP_OFFSET)))
		goto fallback_unlock;
	if (iph->protocol != IPPROTO_TCP && iph->protocol != IPPROTO_UDP)
		goto fallback_unlock;
	pkt_len = ntohs(iph->tot_len);
	l4_off = sizeof(struct iphdr);
	if (pkt_len < l4_off + 8 || pkt_len > skb->len)
		goto fallback_unlock;
	if (iph->protocol == IPPROTO_TCP) {
		struct tcphdr *th_chk;

		if (pkt_len < l4_off + sizeof(struct tcphdr))
			goto fallback_unlock;
		th_chk = (struct tcphdr *)(skb->data + l4_off);
		if (th_chk->syn || th_chk->fin || th_chk->rst)
			goto fallback_unlock;
	}

	/* Verify TX ring has room before mutating skb in-place */
	spin_lock_irqsave(&mbim->io_lock, flags);
	tx_full = (!mbim->tx_cur && list_empty(&mbim->tx_reqs));
	spin_unlock_irqrestore(&mbim->io_lock, flags);
	if (tx_full)
		goto fallback_unlock;

	sport = *(__be16 *)(skb->data + l4_off);
	dport = *(__be16 *)(skb->data + l4_off + 2);
	memset(&tuple, 0, sizeof(tuple));
	tuple.src.l3num = AF_INET;
	tuple.src.u3.ip = iph->saddr;
	tuple.src.u.all = sport;
	tuple.dst.protonum = iph->protocol;
	tuple.dst.u3.ip = iph->daddr;
	tuple.dst.u.all = dport;

	h = nf_conntrack_find_get(&init_net, &nf_ct_zone_dflt, &tuple);
	if (!h)
		goto fallback_unlock;
	if (NF_CT_DIRECTION(h) != IP_CT_DIR_REPLY) {
		nf_ct_put(nf_ct_tuplehash_to_ctrack(h));
		goto fallback_unlock;
	}
	ct = nf_ct_tuplehash_to_ctrack(h);
	if (!test_bit(IPS_CONFIRMED_BIT, &ct->status) ||
	    !test_bit(IPS_SRC_NAT_BIT, &ct->status)) {
		nf_ct_put(ct);
		goto fallback_unlock;
	}
	orig = &ct->tuplehash[IP_CT_DIR_ORIGINAL].tuple;
	if (orig->src.l3num != AF_INET || orig->src.u3.ip != MBIM_CLIENT_IP_BE) {
		nf_ct_put(ct);
		goto fallback_unlock;
	}
	new_dst = orig->src.u3.ip;
	new_dport = orig->src.u.all;
	gnm_mbim_ct_keepalive(ct, skb, iph->protocol);
	nf_ct_put(ct);

	/* Trim tail padding if carrier padded past iph->tot_len */
	if (skb->len > pkt_len)
		skb_trim(skb, pkt_len);

	/* Rewrite IPv4 TTL + destination IP + L4 dest port with exact incremental checksums */
	old_ttl = iph->ttl;
	iph->ttl = old_ttl - 1;
	csum_replace2(&iph->check, htons((u16)old_ttl << 8),
		      htons((u16)(old_ttl - 1) << 8));
	old_dst = iph->daddr;
	csum_replace4(&iph->check, old_dst, new_dst);
	iph->daddr = new_dst;

	if (iph->protocol == IPPROTO_TCP) {
		struct tcphdr *th = (struct tcphdr *)(skb->data + l4_off);

		inet_proto_csum_replace4(&th->check, skb, old_dst, new_dst, true);
		if (dport != new_dport) {
			inet_proto_csum_replace2(&th->check, skb, dport, new_dport, false);
			th->dest = new_dport;
		}
	} else {
		struct udphdr *uh = (struct udphdr *)(skb->data + l4_off);

		if (uh->check) {
			inet_proto_csum_replace4(&uh->check, skb, old_dst, new_dst, true);
			if (dport != new_dport)
				inet_proto_csum_replace2(&uh->check, skb, dport, new_dport, false);
		}
		if (dport != new_dport)
			uh->dest = new_dport;
	}

	skb->dev = mbim->net;
	skb->protocol = htons(ETH_P_IP);
	skb->pkt_type = PACKET_HOST;
	/* v65: queue through mbim0 fq_codel qdisc (eliminates BUSY drop race & DL bloat) */
	dev_queue_xmit(skb);
	rcu_read_unlock_bh();
	atomic64_inc(&g_mbim_fp_pkts);
	atomic64_add(pkt_len, &g_mbim_fp_bytes);
	return 0;

fallback_unlock:
	rcu_read_unlock_bh();
	atomic64_inc(&g_mbim_fp_fallback);
	return -1;
}

static const struct net_device_ops mbim_netdev_ops = {
	.ndo_open	= mbim_net_open,
	.ndo_stop	= mbim_net_stop,
	.ndo_start_xmit	= mbim_net_xmit,
};

static void mbim_net_setup(struct net_device *net)
{
	net->netdev_ops		= &mbim_netdev_ops;
	net->type		= ARPHRD_NONE;
	net->flags		= IFF_NOARP | IFF_POINTOPOINT | IFF_MULTICAST;
	net->hard_header_len	= 0;
	net->addr_len		= 0;
	net->mtu		= MBIM_DEFAULT_MTU;
	net->min_mtu		= 576;
	net->max_mtu		= MBIM_DEFAULT_MTU;
	net->tx_queue_len	= 2500;
}

/*-------------------------------------------------------------------------*/
/* Endpoint request allocation / data enable & disable */

static void mbim_free_io_reqs(struct f_mbim *mbim)
{
	struct list_head tx_tmp, rx_tmp;
	struct usb_request *req, *tmp;
	unsigned long flags;

	INIT_LIST_HEAD(&tx_tmp);
	INIT_LIST_HEAD(&rx_tmp);

	spin_lock_irqsave(&mbim->io_lock, flags);
	if (mbim->tx_cur) {
		list_add_tail(&mbim->tx_cur->list, &mbim->tx_reqs);
		mbim->tx_cur = NULL;
		mbim->tx_cur_count = 0;
		mbim->tx_cur_data_end = 0;
	}
	mbim->tx_in_flight = 0;
	list_splice_init(&mbim->tx_reqs, &tx_tmp);
	list_splice_init(&mbim->rx_reqs, &rx_tmp);
	spin_unlock_irqrestore(&mbim->io_lock, flags);

	list_for_each_entry_safe(req, tmp, &tx_tmp, list) {
		list_del(&req->list);
		kfree(req->buf);
		usb_ep_free_request(mbim->in_ep, req);
	}
	list_for_each_entry_safe(req, tmp, &rx_tmp, list) {
		list_del(&req->list);
		kfree(req->buf);
		usb_ep_free_request(mbim->out_ep, req);
	}
}

static int mbim_alloc_io_reqs(struct f_mbim *mbim)
{
	int i;

	for (i = 0; i < MBIM_QDEPTH; i++) {
		struct usb_request *req;

		req = usb_ep_alloc_request(mbim->in_ep, GFP_KERNEL);
		if (!req)
			goto err;
		req->buf = kmalloc(MBIM_NTB_IN_SIZE, GFP_KERNEL);
		if (!req->buf) {
			usb_ep_free_request(mbim->in_ep, req);
			goto err;
		}
		req->complete = mbim_tx_complete;
		req->context = mbim;
		list_add_tail(&req->list, &mbim->tx_reqs);

		req = usb_ep_alloc_request(mbim->out_ep, GFP_KERNEL);
		if (!req)
			goto err;
		req->buf = kmalloc(MBIM_NTB_OUT_SIZE, GFP_KERNEL);
		if (!req->buf) {
			usb_ep_free_request(mbim->out_ep, req);
			goto err;
		}
		req->length = MBIM_NTB_OUT_SIZE;
		req->complete = mbim_rx_complete;
		req->context = mbim;
		list_add_tail(&req->list, &mbim->rx_reqs);
	}
	return 0;
err:
	mbim_free_io_reqs(mbim);
	INIT_LIST_HEAD(&mbim->tx_reqs);
	INIT_LIST_HEAD(&mbim->rx_reqs);
	return -ENOMEM;
}

static void mbim_start_rx(struct f_mbim *mbim)
{
	struct usb_request *req;
	unsigned long flags;

	for (;;) {
		spin_lock_irqsave(&mbim->io_lock, flags);
		if (list_empty(&mbim->rx_reqs)) {
			spin_unlock_irqrestore(&mbim->io_lock, flags);
			break;
		}
		req = list_first_entry(&mbim->rx_reqs, struct usb_request, list);
		list_del(&req->list);
		spin_unlock_irqrestore(&mbim->io_lock, flags);

		req->length = MBIM_NTB_OUT_SIZE;
		if (usb_ep_queue(mbim->out_ep, req, GFP_ATOMIC) < 0) {
			spin_lock_irqsave(&mbim->io_lock, flags);
			list_add_tail(&req->list, &mbim->rx_reqs);
			spin_unlock_irqrestore(&mbim->io_lock, flags);
			break;
		}
	}
}

/*-------------------------------------------------------------------------*/
/* USB Control Requests (Class-Specific MBIM/NCM) */

static struct usb_cdc_ncm_ntb_parameters mbim_ntb_params = {
	.wLength			= cpu_to_le16(sizeof(mbim_ntb_params)),
	.bmNtbFormatsSupported		= cpu_to_le16(0x0003), /* NTB16 + NTB32 */
	.dwNtbInMaxSize			= cpu_to_le32(MBIM_NTB_IN_SIZE),
	.wNdpInDivisor			= cpu_to_le16(4),
	.wNdpInPayloadRemainder		= cpu_to_le16(0),
	.wNdpInAlignment		= cpu_to_le16(4),
	.dwNtbOutMaxSize		= cpu_to_le32(MBIM_NTB_OUT_SIZE),
	.wNdpOutDivisor			= cpu_to_le16(4),
	.wNdpOutPayloadRemainder	= cpu_to_le16(0),
	.wNdpOutAlignment		= cpu_to_le16(4),
	.wNtbOutMaxDatagrams		= cpu_to_le16(MBIM_MAX_DGRAMS),
};

static int mbim_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
	struct f_mbim *mbim = func_to_mbim(f);
	struct usb_composite_dev *cdev = f->config->cdev;
	struct usb_request *req = cdev->req;
	u16 w_index = le16_to_cpu(ctrl->wIndex);
	u16 w_value = le16_to_cpu(ctrl->wValue);
	u16 w_length = le16_to_cpu(ctrl->wLength);
	int value = -EOPNOTSUPP;
	unsigned long flags;

	if (w_index != mbim->ctrl_id)
		return -EOPNOTSUPP;

	switch ((ctrl->bRequestType << 8) | ctrl->bRequest) {
	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| USB_CDC_SEND_ENCAPSULATED_COMMAND:
		if (w_length == 0 || w_length > MBIM_MAX_CTRL_MSG)
			return -EINVAL;
		req->context = mbim;
		req->complete = mbim_ep0_cmd_complete;
		value = w_length;
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| USB_CDC_GET_ENCAPSULATED_RESPONSE: {
		struct mbim_ctrl_msg *msg = NULL;

		spin_lock_irqsave(&mbim->ctrl_lock, flags);
		if (!list_empty(&mbim->rsp_queue)) {
			msg = list_first_entry(&mbim->rsp_queue,
					       struct mbim_ctrl_msg, list);
			list_del(&msg->list);
			mbim->rsp_qlen--;
			kfree(mbim->pending_rsp);
			mbim->pending_rsp = msg;
		}
		spin_unlock_irqrestore(&mbim->ctrl_lock, flags);

		if (msg) {
			value = min_t(u16, w_length, msg->len);
			memcpy(req->buf, msg->data, value);
			req->context = mbim;
			req->complete = mbim_ep0_rsp_complete;
		} else {
			value = 0;
		}
		break;
	}

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| MBIM_USB_REQ_RESET_FUNCTION:
		hrtimer_try_to_cancel(&mbim->tx_timer);
		mbim_clear_ctrl_queues(mbim);
		spin_lock_irqsave(&mbim->ctrl_lock, flags);
		mbim->notify_busy = false;
		spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
		mbim->tx_seq = 0;
		wake_up_interruptible_all(&mbim->ctrl_wq);
		pr_info("f_mbim: RESET_FUNCTION\n");
		value = 0;
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| USB_CDC_GET_NTB_PARAMETERS:
		value = min_t(u16, w_length, sizeof(mbim_ntb_params));
		memcpy(req->buf, &mbim_ntb_params, value);
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| USB_CDC_GET_NTB_FORMAT:
		value = min_t(u16, w_length, 2);
		put_unaligned_le16(mbim->is_ntb32 ? 1 : 0, req->buf);
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| USB_CDC_SET_NTB_FORMAT:
		if (w_value == 0)
			mbim->is_ntb32 = false;
		else if (w_value == 1)
			mbim->is_ntb32 = true;
		else
			return -EINVAL;
		pr_info("f_mbim: SET_NTB_FORMAT -> %s\n", mbim->is_ntb32 ? "NTB32" : "NTB16");
		value = 0;
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| USB_CDC_GET_NTB_INPUT_SIZE:
		if (w_length >= 8) {
			value = 8;
			put_unaligned_le32(mbim->ntb_input_size, req->buf);
			put_unaligned_le16(mbim->ntb_in_max_dgrams, (u8 *)req->buf + 4);
			put_unaligned_le16(0, (u8 *)req->buf + 6);
		} else {
			value = min_t(u16, w_length, 4);
			put_unaligned_le32(mbim->ntb_input_size, req->buf);
		}
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| USB_CDC_SET_NTB_INPUT_SIZE:
		if (w_length < 4 || w_length > 8)
			return -EINVAL;
		req->context = mbim;
		req->complete = mbim_ep0_set_ntb_size_complete;
		value = w_length;
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| USB_CDC_GET_MAX_DATAGRAM_SIZE:
		value = min_t(u16, w_length, 2);
		put_unaligned_le16(mbim->max_dgram_size, req->buf);
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
		| USB_CDC_SET_MAX_DATAGRAM_SIZE:
		if (w_length < 2)
			return -EINVAL;
		req->context = mbim;
		req->complete = mbim_ep0_set_dgram_size_complete;
		value = min_t(u16, w_length, 2);
		break;

	default:
		return -EOPNOTSUPP;
	}

	if (value >= 0) {
		req->zero = (value < w_length);
		req->length = value;
		value = usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
	}
	return value;
}

static int mbim_set_alt(struct usb_function *f, unsigned int intf, unsigned int alt)
{
	struct f_mbim *mbim = func_to_mbim(f);
	struct usb_composite_dev *cdev = f->config->cdev;
	int ret;

	if (intf == mbim->ctrl_id) {
		if (mbim->notify_ep->enabled)
			usb_ep_disable(mbim->notify_ep);
		ret = config_ep_by_speed(cdev->gadget, f, mbim->notify_ep);
		if (ret)
			return ret;
		ret = usb_ep_enable(mbim->notify_ep);
		if (ret)
			return ret;
		mbim_do_notify(mbim);
		return 0;
	}

	if (intf == mbim->data_id) {
		if (mbim->data_active) {
			mbim->data_active = false;
			netif_carrier_off(mbim->net);
			netif_stop_queue(mbim->net);
			if (mbim->in_ep->enabled)
				usb_ep_disable(mbim->in_ep);
			if (mbim->out_ep->enabled)
				usb_ep_disable(mbim->out_ep);
		}
		if (alt == 1) {
			ret = config_ep_by_speed(cdev->gadget, f, mbim->in_ep);
			if (ret)
				return ret;
			ret = config_ep_by_speed(cdev->gadget, f, mbim->out_ep);
			if (ret)
				return ret;
			ret = usb_ep_enable(mbim->in_ep);
			if (ret)
				return ret;
			ret = usb_ep_enable(mbim->out_ep);
			if (ret) {
				usb_ep_disable(mbim->in_ep);
				return ret;
			}
			mbim->data_active = true;
			mbim_start_rx(mbim);
			netif_carrier_on(mbim->net);
			netif_wake_queue(mbim->net);
		}
		return 0;
	}

	return -EINVAL;
}

static int mbim_get_alt(struct usb_function *f, unsigned int intf)
{
	struct f_mbim *mbim = func_to_mbim(f);

	if (intf == mbim->ctrl_id)
		return 0;
	if (intf == mbim->data_id)
		return mbim->data_active ? 1 : 0;
	return -EINVAL;
}

static void mbim_disable(struct usb_function *f)
{
	struct f_mbim *mbim = func_to_mbim(f);
	unsigned long flags;

	mbim->data_active = false;
	hrtimer_cancel(&mbim->tx_timer);
	netif_carrier_off(mbim->net);
	netif_stop_queue(mbim->net);
	spin_lock_irqsave(&mbim->io_lock, flags);
	if (mbim->tx_cur) {
		list_add_tail(&mbim->tx_cur->list, &mbim->tx_reqs);
		mbim->tx_cur = NULL;
		mbim->tx_cur_count = 0;
		mbim->tx_cur_data_end = 0;
	}
	spin_unlock_irqrestore(&mbim->io_lock, flags);
	if (mbim->notify_ep && mbim->notify_ep->enabled)
		usb_ep_disable(mbim->notify_ep);
	if (mbim->in_ep && mbim->in_ep->enabled)
		usb_ep_disable(mbim->in_ep);
	if (mbim->out_ep && mbim->out_ep->enabled)
		usb_ep_disable(mbim->out_ep);
	mbim_clear_ctrl_queues(mbim);
}

static int mbim_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct f_mbim *mbim = func_to_mbim(f);
	struct f_mbim_opts *opts = container_of(f->fi, struct f_mbim_opts, func_inst);
	struct usb_composite_dev *cdev = c->cdev;
	struct usb_string *us;
	struct usb_ep *ep;
	int status;

	mutex_lock(&opts->lock);
	if (!opts->bound) {
		struct f_mbim **priv = netdev_priv(opts->net);
		*priv = mbim;
		status = register_netdev(opts->net);
		if (status) {
			mutex_unlock(&opts->lock);
			return status;
		}
		opts->bound = true;
	} else {
		struct f_mbim **priv = netdev_priv(opts->net);
		*priv = mbim;
	}
	mutex_unlock(&opts->lock);
	mbim->net = opts->net;

	us = usb_gstrings_attach(cdev, mbim_strings, ARRAY_SIZE(mbim_string_defs));
	if (IS_ERR(us))
		return PTR_ERR(us);

	mbim_ctrl_intf.iInterface = us[0].id;
	mbim_data_intf.iInterface = us[1].id;
	mbim_iad_desc.iFunction = us[2].id;

	status = usb_interface_id(c, f);
	if (status < 0)
		return status;
	mbim->ctrl_id = status;
	mbim_iad_desc.bFirstInterface = status;
	mbim_ctrl_intf.bInterfaceNumber = status;
	mbim_union_desc.bMasterInterface0 = status;

	status = usb_interface_id(c, f);
	if (status < 0)
		return status;
	mbim->data_id = status;
	mbim_data_nop_intf.bInterfaceNumber = status;
	mbim_data_intf.bInterfaceNumber = status;
	mbim_union_desc.bSlaveInterface0 = status;

	ep = usb_ep_autoconfig(cdev->gadget, &mbim_fs_in_desc);
	if (!ep)
		return -ENODEV;
	mbim->in_ep = ep;

	ep = usb_ep_autoconfig(cdev->gadget, &mbim_fs_out_desc);
	if (!ep)
		return -ENODEV;
	mbim->out_ep = ep;

	ep = usb_ep_autoconfig(cdev->gadget, &mbim_fs_notify_desc);
	if (!ep)
		return -ENODEV;
	mbim->notify_ep = ep;

	mbim->notify_req = usb_ep_alloc_request(mbim->notify_ep, GFP_KERNEL);
	if (!mbim->notify_req)
		return -ENOMEM;
	mbim->notify_req->buf = kzalloc(sizeof(struct usb_cdc_notification), GFP_KERNEL);
	if (!mbim->notify_req->buf)
		return -ENOMEM;
	mbim->notify_req->complete = mbim_notify_complete;
	mbim->notify_req->context = mbim;

	mbim_hs_in_desc.bEndpointAddress = mbim_fs_in_desc.bEndpointAddress;
	mbim_hs_out_desc.bEndpointAddress = mbim_fs_out_desc.bEndpointAddress;
	mbim_hs_notify_desc.bEndpointAddress = mbim_fs_notify_desc.bEndpointAddress;
	mbim_ss_in_desc.bEndpointAddress = mbim_fs_in_desc.bEndpointAddress;
	mbim_ss_out_desc.bEndpointAddress = mbim_fs_out_desc.bEndpointAddress;
	mbim_ss_notify_desc.bEndpointAddress = mbim_fs_notify_desc.bEndpointAddress;

	mbim_ext_desc.bcdMBIMExtendedVersion = cpu_to_le16(
		opts->ext_version ? opts->ext_version : MBIM_DEFAULT_EXT_VER);
	mbim->agg_us = opts->agg_us;
	mbim->max_ntb_size = opts->max_ntb_size ? opts->max_ntb_size : MBIM_NTB_IN_SIZE;
	mbim->ntb_input_size = mbim->max_ntb_size;
	mbim->ntb_in_max_dgrams = MBIM_MAX_DGRAMS;
	status = usb_assign_descriptors(f, mbim_fs_function, mbim_hs_function,
					mbim_ss_function, NULL);
	if (status)
		return status;

	status = mbim_alloc_io_reqs(mbim);
	if (status) {
		pr_err("f_mbim: mbim_alloc_io_reqs failed: %d\n", status);
		usb_free_all_descriptors(f);
		return status;
	}

	mutex_lock(&mbim_dev_mutex);
	{
		unsigned long flags;
		spin_lock_irqsave(&mbim->ctrl_lock, flags);
		mbim->closing = false;
		spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
	}
	mbim->misc.minor = MISC_DYNAMIC_MINOR;
	mbim->misc.name = "mbim_ctrl";
	mbim->misc.fops = &mbim_ctrl_fops;
	mbim->misc.mode = 0660;
	status = misc_register(&mbim->misc);
	if (status) {
		pr_err("f_mbim: misc_register(mbim_ctrl) failed: %d\n", status);
		mutex_unlock(&mbim_dev_mutex);
		mbim_free_io_reqs(mbim);
		usb_free_all_descriptors(f);
		return status;
	}
	mbim->misc_registered = true;
	skb_queue_head_init(&mbim->fp_tx_q);
	INIT_WORK(&mbim->fp_tx_work, mbim_fp_tx_worker);
	mbim->fp_wq = alloc_ordered_workqueue("mbim_fp_tx", WQ_HIGHPRI | WQ_MEM_RECLAIM);
	rcu_assign_pointer(g_mbim, mbim);
	mutex_unlock(&mbim_dev_mutex);

	pr_info("f_mbim: bound (ext=0x%04x, ntb=%u, dgrams=%u, qdepth=%u, agg_us=%u)\n",
		opts->ext_version, mbim->max_ntb_size, MBIM_MAX_DGRAMS,
		MBIM_QDEPTH, mbim->agg_us);
	return 0;
}

static void mbim_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct f_mbim *mbim = func_to_mbim(f);
	struct f_mbim_opts *opts = container_of(f->fi, struct f_mbim_opts, func_inst);
	unsigned long flags;

	/* 1. Stop data & endpoints and detach RCU global before freeing any request buffers */
	spin_lock_irqsave(&mbim->ctrl_lock, flags);
	mbim->closing = true;
	spin_unlock_irqrestore(&mbim->ctrl_lock, flags);
	wake_up_interruptible_all(&mbim->ctrl_wq);

	mutex_lock(&mbim_dev_mutex);
	if (rcu_dereference_protected(g_mbim, lockdep_is_held(&mbim_dev_mutex)) == mbim)
		rcu_assign_pointer(g_mbim, NULL);
	mutex_unlock(&mbim_dev_mutex);
	synchronize_rcu();

	mbim_disable(f);
	cancel_work_sync(&mbim->fp_tx_work);
	if (mbim->fp_wq) {
		destroy_workqueue(mbim->fp_wq);
		mbim->fp_wq = NULL;
	}
	skb_queue_purge(&mbim->fp_tx_q);

	/* 2. Detach net_device private pointer so mbim_net_xmit never sees freed mbim */
	mutex_lock(&opts->lock);
	if (opts->net) {
		struct f_mbim **priv = netdev_priv(opts->net);
		if (*priv == mbim)
			*priv = NULL;
	}
	mutex_unlock(&opts->lock);

	/* 3. Unregister /dev/mbim_ctrl so no new open() can attach */
	mutex_lock(&mbim_dev_mutex);
	if (mbim->misc_registered) {
		misc_deregister(&mbim->misc);
		mbim->misc_registered = false;
	}
	mutex_unlock(&mbim_dev_mutex);

	mbim_clear_ctrl_queues(mbim);
	mbim_free_io_reqs(mbim);
	INIT_LIST_HEAD(&mbim->tx_reqs);
	INIT_LIST_HEAD(&mbim->rx_reqs);

	if (mbim->notify_req) {
		kfree(mbim->notify_req->buf);
		usb_ep_free_request(mbim->notify_ep, mbim->notify_req);
		mbim->notify_req = NULL;
	}
	usb_free_all_descriptors(f);
}

/*-------------------------------------------------------------------------*/
/* Configfs attributes & registration */

static inline struct f_mbim_opts *to_f_mbim_opts(struct config_item *item)
{
	return container_of(to_config_group(item), struct f_mbim_opts,
			    func_inst.group);
}

static ssize_t f_mbim_opts_ifname_show(struct config_item *item, char *page)
{
	struct f_mbim_opts *opts = to_f_mbim_opts(item);
	int ret;

	mutex_lock(&opts->lock);
	ret = sprintf(page, "%s\n", opts->net ? opts->net->name : "");
	mutex_unlock(&opts->lock);
	return ret;
}

CONFIGFS_ATTR_RO(f_mbim_opts_, ifname);

static ssize_t f_mbim_opts_ext_version_show(struct config_item *item, char *page)
{
	struct f_mbim_opts *opts = to_f_mbim_opts(item);
	int ret;

	mutex_lock(&opts->lock);
	ret = sprintf(page, "0x%04x\n", opts->ext_version ? opts->ext_version : 0x0100);
	mutex_unlock(&opts->lock);
	return ret;
}

static ssize_t f_mbim_opts_ext_version_store(struct config_item *item,
					     const char *page, size_t len)
{
	struct f_mbim_opts *opts = to_f_mbim_opts(item);
	u16 val;
	int ret;

	ret = kstrtou16(page, 0, &val);
	if (ret)
		return ret;
	if (val != 0x0100 && val != 0x0200 && val != 0x0300 && val != 0x0400)
		return -EINVAL;
	mutex_lock(&opts->lock);
	opts->ext_version = val;
	mutex_unlock(&opts->lock);
	return len;
}

CONFIGFS_ATTR(f_mbim_opts_, ext_version);

static ssize_t f_mbim_opts_agg_us_show(struct config_item *item, char *page)
{
	struct f_mbim_opts *opts = to_f_mbim_opts(item);
	int ret;

	mutex_lock(&opts->lock);
	ret = sprintf(page, "%u\n", opts->agg_us);
	mutex_unlock(&opts->lock);
	return ret;
}

static ssize_t f_mbim_opts_agg_us_store(struct config_item *item,
					const char *page, size_t len)
{
	struct f_mbim_opts *opts = to_f_mbim_opts(item);
	u32 val;
	int ret;

	ret = kstrtou32(page, 0, &val);
	if (ret)
		return ret;
	if (val > 2000)
		return -EINVAL;
	mutex_lock(&opts->lock);
	opts->agg_us = val;
	mutex_unlock(&opts->lock);
	mutex_lock(&mbim_dev_mutex);
	if (g_mbim && !g_mbim->closing)
		g_mbim->agg_us = val;
	mutex_unlock(&mbim_dev_mutex);
	return len;
}

CONFIGFS_ATTR(f_mbim_opts_, agg_us);

static ssize_t f_mbim_opts_max_ntb_size_show(struct config_item *item, char *page)
{
	struct f_mbim_opts *opts = to_f_mbim_opts(item);
	int ret;

	mutex_lock(&opts->lock);
	ret = sprintf(page, "%u\n", opts->max_ntb_size);
	mutex_unlock(&opts->lock);
	return ret;
}

static ssize_t f_mbim_opts_max_ntb_size_store(struct config_item *item,
					      const char *page, size_t len)
{
	struct f_mbim_opts *opts = to_f_mbim_opts(item);
	u32 val;
	int ret;

	ret = kstrtou32(page, 0, &val);
	if (ret)
		return ret;
	if (val < MBIM_NTB_MIN_SIZE || val > MBIM_NTB_IN_SIZE)
		return -EINVAL;
	mutex_lock(&opts->lock);
	opts->max_ntb_size = val;
	mutex_unlock(&opts->lock);
	mutex_lock(&mbim_dev_mutex);
	if (g_mbim && !g_mbim->closing) {
		g_mbim->max_ntb_size = val;
		if (g_mbim->ntb_input_size > val)
			g_mbim->ntb_input_size = val;
	}
	mutex_unlock(&mbim_dev_mutex);
	return len;
}

CONFIGFS_ATTR(f_mbim_opts_, max_ntb_size);

static ssize_t f_mbim_opts_stats_show(struct config_item *item, char *page)
{
	int ret;

	mutex_lock(&mbim_dev_mutex);
	if (!g_mbim || g_mbim->closing) {
		mutex_unlock(&mbim_dev_mutex);
		return sprintf(page, "bound=0\n");
	}
	ret = sprintf(page,
		      "bound=1\ndata_active=%d\nctrl_open=%d\nis_ntb32=%d\n"
		      "ntb_in_size=%u\nmax_ntb_size=%u\nmax_dgrams=%u\n"
		      "max_dgram_size=%u\nagg_us=%u\ntx_in_flight=%d\n"
		      "tx_ntbs=%lld\ntx_dgrams=%lld\nrx_ntbs=%lld\nrx_dgrams=%lld\n"
		      "cmd_qlen=%d\nrsp_qlen=%d\n",
		      g_mbim->data_active ? 1 : 0,
		      g_mbim->ctrl_open ? 1 : 0,
		      g_mbim->is_ntb32 ? 1 : 0,
		      g_mbim->ntb_input_size,
		      g_mbim->max_ntb_size,
		      g_mbim->ntb_in_max_dgrams,
		      g_mbim->max_dgram_size,
		      g_mbim->agg_us,
		      g_mbim->tx_in_flight,
		      (long long)atomic64_read(&g_mbim->stat_tx_ntbs),
		      (long long)atomic64_read(&g_mbim->stat_tx_dgrams),
		      (long long)atomic64_read(&g_mbim->stat_rx_ntbs),
		      (long long)atomic64_read(&g_mbim->stat_rx_dgrams),
		      g_mbim->cmd_qlen,
		      g_mbim->rsp_qlen);
	mutex_unlock(&mbim_dev_mutex);
	return ret;
}

CONFIGFS_ATTR_RO(f_mbim_opts_, stats);

static ssize_t f_mbim_opts_fastpath_show(struct config_item *item, char *page)
{
	return sprintf(page, "%u\n", READ_ONCE(g_mbim_fastpath));
}

static ssize_t f_mbim_opts_fastpath_store(struct config_item *item,
					  const char *page, size_t len)
{
	u32 val;

	if (kstrtou32(page, 0, &val) || val > 1)
		return -EINVAL;
	WRITE_ONCE(g_mbim_fastpath, val);
	return len;
}

CONFIGFS_ATTR(f_mbim_opts_, fastpath);

static ssize_t f_mbim_opts_fastpath_stats_show(struct config_item *item, char *page)
{
	return sprintf(page,
		       "enabled=%u\npkts=%lld\nbytes=%lld\nfallback=%lld\ntx_pkts=%lld\ntx_bytes=%lld\n",
		       READ_ONCE(g_mbim_fastpath),
		       (long long)atomic64_read(&g_mbim_fp_pkts),
		       (long long)atomic64_read(&g_mbim_fp_bytes),
		       (long long)atomic64_read(&g_mbim_fp_fallback),
		       (long long)atomic64_read(&g_mbim_fp_tx_pkts),
		       (long long)atomic64_read(&g_mbim_fp_tx_bytes));
}

CONFIGFS_ATTR_RO(f_mbim_opts_, fastpath_stats);

static struct configfs_attribute *mbim_attrs[] = {
	&f_mbim_opts_attr_ifname,
	&f_mbim_opts_attr_ext_version,
	&f_mbim_opts_attr_agg_us,
	&f_mbim_opts_attr_max_ntb_size,
	&f_mbim_opts_attr_stats,
	&f_mbim_opts_attr_fastpath,
	&f_mbim_opts_attr_fastpath_stats,
	NULL,
};

static struct config_item_type mbim_func_type = {
	.ct_attrs	= mbim_attrs,
	.ct_owner	= THIS_MODULE,
};

static void mbim_free_inst(struct usb_function_instance *fi)
{
	struct f_mbim_opts *opts = container_of(fi, struct f_mbim_opts, func_inst);

	if (opts->net) {
		if (opts->bound)
			unregister_netdev(opts->net);
		free_netdev(opts->net);
	}
	kfree(opts);
}

static struct usb_function_instance *mbim_alloc_inst(void)
{
	struct f_mbim_opts *opts;

	opts = kzalloc(sizeof(*opts), GFP_KERNEL);
	if (!opts)
		return ERR_PTR(-ENOMEM);
	mutex_init(&opts->lock);
	opts->ext_version = MBIM_DEFAULT_EXT_VER;
	opts->agg_us = MBIM_DEFAULT_AGG_US;
	opts->max_ntb_size = MBIM_NTB_IN_SIZE;
	opts->func_inst.free_func_inst = mbim_free_inst;
	opts->net = alloc_netdev(sizeof(struct f_mbim *), "mbim%d",
				 NET_NAME_UNKNOWN, mbim_net_setup);
	if (!opts->net) {
		kfree(opts);
		return ERR_PTR(-ENOMEM);
	}
	config_group_init_type_name(&opts->func_inst.group, "", &mbim_func_type);
	return &opts->func_inst;
}

static void mbim_free(struct usb_function *f)
{
	struct f_mbim *mbim = func_to_mbim(f);
	struct f_mbim_opts *opts = container_of(f->fi, struct f_mbim_opts, func_inst);

	mbim_put(mbim);
	mutex_lock(&opts->lock);
	opts->refcnt--;
	mutex_unlock(&opts->lock);
}

static struct usb_function *mbim_alloc(struct usb_function_instance *fi)
{
	struct f_mbim_opts *opts = container_of(fi, struct f_mbim_opts, func_inst);
	struct f_mbim *mbim;

	mbim = kzalloc(sizeof(*mbim), GFP_KERNEL);
	if (!mbim)
		return ERR_PTR(-ENOMEM);

	kref_init(&mbim->ref);
	spin_lock_init(&mbim->io_lock);
	spin_lock_init(&mbim->ctrl_lock);
	init_waitqueue_head(&mbim->ctrl_wq);
	INIT_LIST_HEAD(&mbim->tx_reqs);
	INIT_LIST_HEAD(&mbim->rx_reqs);
	INIT_LIST_HEAD(&mbim->cmd_queue);
	INIT_LIST_HEAD(&mbim->rsp_queue);
	hrtimer_init(&mbim->tx_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	mbim->tx_timer.function = mbim_tx_timer_fn;
	mbim->ntb_input_size = opts->max_ntb_size;
	mbim->max_ntb_size = opts->max_ntb_size;
	mbim->ntb_in_max_dgrams = MBIM_MAX_DGRAMS;
	mbim->max_dgram_size = MBIM_DEFAULT_MTU;
	mbim->agg_us = opts->agg_us;

	mutex_lock(&opts->lock);
	opts->refcnt++;
	mutex_unlock(&opts->lock);

	mbim->func.name		= "mbim";
	mbim->func.bind		= mbim_bind;
	mbim->func.unbind	= mbim_unbind;
	mbim->func.set_alt	= mbim_set_alt;
	mbim->func.get_alt	= mbim_get_alt;
	mbim->func.disable	= mbim_disable;
	mbim->func.setup	= mbim_setup;
	mbim->func.free_func	= mbim_free;

	return &mbim->func;
}

DECLARE_USB_FUNCTION_INIT(mbim, mbim_alloc_inst, mbim_alloc);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("GalaxyNetMaster");
MODULE_DESCRIPTION("USB CDC-MBIM 1.0 configfs gadget function");
