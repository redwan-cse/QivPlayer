// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <qiv/abi/qiv_net_abi.h>

struct qiv_net_priv {
	struct qiv_device *qdev;
	struct net_device *ndev;
	void *ring_mem;
	struct QivNetControlPage *ctrl;
	struct qiv_ring_view tx_ring;
	struct qiv_ring_view rx_ring;
	spinlock_t tx_lock;
	struct work_struct rx_work;
	u8 tx_staging[sizeof(struct QivNetFrameHeader) + QIV_NET_MAX_FRAME];
	u8 rx_staging[QIV_NET_MAX_FRAME];
};

static int qiv_net_open(struct net_device *ndev)
{
	netif_carrier_on(ndev);
	netif_start_queue(ndev);
	return 0;
}

static int qiv_net_stop(struct net_device *ndev)
{
	netif_stop_queue(ndev);
	netif_carrier_off(ndev);
	return 0;
}

static netdev_tx_t qiv_net_start_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct qiv_net_priv *priv = netdev_priv(ndev);
	struct QivNetFrameHeader hdr;
	unsigned long flags;
	bool should_ring = false;
	bool pushed;

	if (skb->len == 0 || skb->len > QIV_NET_MAX_FRAME) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (skb_linearize(skb) != 0) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	hdr.frame_len = skb->len;
	hdr.flags = 0u;

	spin_lock_irqsave(&priv->tx_lock, flags);
	memcpy(priv->tx_staging, &hdr, sizeof(hdr));
	memcpy(priv->tx_staging + sizeof(hdr), skb->data, skb->len);
	pushed = qiv_ring_push(&priv->tx_ring, priv->tx_staging,
			       sizeof(hdr) + skb->len, &should_ring);
	spin_unlock_irqrestore(&priv->tx_lock, flags);

	if (pushed) {
		ndev->stats.tx_packets++;
		ndev->stats.tx_bytes += skb->len;
		if (should_ring)
			qiv_bus_ring_doorbell(priv->qdev);
	} else {
		ndev->stats.tx_dropped++;
		qiv_bus_ring_doorbell(priv->qdev);
	}

	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops qiv_net_ops = {
	.ndo_open       = qiv_net_open,
	.ndo_stop       = qiv_net_stop,
	.ndo_start_xmit = qiv_net_start_xmit,
};

static const struct ethtool_ops qiv_ethtool_ops = {
	.get_link = ethtool_op_get_link,
};

static void qiv_net_rx_work_fn(struct work_struct *work)
{
	struct qiv_net_priv *priv = container_of(work, struct qiv_net_priv, rx_work);
	struct net_device *ndev = priv->ndev;

	for (;;) {
		while (qiv_ring_readable(&priv->rx_ring) >= sizeof(struct QivNetFrameHeader)) {
			struct QivNetFrameHeader hdr;
			struct sk_buff *skb;
			size_t got = 0;

			if (qiv_ring_pop(&priv->rx_ring, &hdr, sizeof(hdr)) != sizeof(hdr))
				break;
			if (hdr.frame_len == 0u || hdr.frame_len > QIV_NET_MAX_FRAME) {
				u8 discard[256];
				ndev->stats.rx_errors++;
				while (qiv_ring_pop(&priv->rx_ring, discard, sizeof(discard)) > 0)
					;
				break;
			}
			while (got < hdr.frame_len) {
				size_t n = qiv_ring_pop(&priv->rx_ring,
							priv->rx_staging + got,
							hdr.frame_len - got);
				if (n == 0)
					break;
				got += n;
			}
			if (got != hdr.frame_len) {
				ndev->stats.rx_errors++;
				break;
			}
			skb = netdev_alloc_skb_ip_align(ndev, hdr.frame_len);
			if (!skb) {
				ndev->stats.rx_dropped++;
				continue;
			}
			skb_put_data(skb, priv->rx_staging, hdr.frame_len);
			skb->protocol = eth_type_trans(skb, ndev);
			ndev->stats.rx_packets++;
			ndev->stats.rx_bytes += hdr.frame_len;
			netif_rx(skb);
		}

		if (xchg(&priv->ctrl->host_irq_pending, 0u) == 0u) {
			if (qiv_ring_readable(&priv->rx_ring) >= sizeof(struct QivNetFrameHeader))
				continue;
			break;
		}
	}
}

static irqreturn_t qiv_net_irq(int irq, void *dev_id)
{
	struct qiv_net_priv *priv = dev_id;

	schedule_work(&priv->rx_work);
	return IRQ_HANDLED;
}

static int qiv_net_probe(struct qiv_device *qdev)
{
	struct net_device *ndev;
	struct qiv_net_priv *priv;
	int ret;

	ndev = alloc_etherdev(sizeof(*priv));
	if (!ndev)
		return -ENOMEM;

	priv = netdev_priv(ndev);
	priv->qdev = qdev;
	priv->ndev = ndev;
	spin_lock_init(&priv->tx_lock);
	INIT_WORK(&priv->rx_work, qiv_net_rx_work_fn);

	priv->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	priv->ctrl = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!priv->ring_mem || !priv->ctrl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (priv->ctrl->magic != QIV_NET_MAGIC ||
	    priv->ctrl->version != QIV_NET_VERSION ||
	    (u64)priv->ctrl->tx_ring_offset > qdev->ring_size ||
	    (u64)priv->ctrl->tx_ring_size > qdev->ring_size - priv->ctrl->tx_ring_offset ||
	    (u64)priv->ctrl->rx_ring_offset > qdev->ring_size ||
	    (u64)priv->ctrl->rx_ring_size > qdev->ring_size - priv->ctrl->rx_ring_offset) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = qiv_ring_attach(&priv->tx_ring,
			      (u8 *)priv->ring_mem + priv->ctrl->tx_ring_offset,
			      priv->ctrl->tx_ring_size);
	if (ret)
		goto err_unmap;

	ret = qiv_ring_attach(&priv->rx_ring,
			      (u8 *)priv->ring_mem + priv->ctrl->rx_ring_offset,
			      priv->ctrl->rx_ring_size);
	if (ret)
		goto err_unmap;

	/* Match Android EthernetTracker default interface regex "(usb|eth)\\d+". */
	strscpy(ndev->name, "eth%d", IFNAMSIZ);
	ndev->netdev_ops = &qiv_net_ops;
	ndev->ethtool_ops = &qiv_ethtool_ops;
	ndev->mtu = QIV_NET_MTU;
	ndev->min_mtu = 68;
	ndev->max_mtu = QIV_NET_MTU;
	eth_hw_addr_set(ndev, priv->ctrl->mac_addr);

	ret = register_netdev(ndev);
	if (ret)
		goto err_unmap;
	netif_carrier_on(ndev);

	ret = request_irq(qdev->irq, qiv_net_irq, 0, "qiv_net", priv);
	if (ret) {
		unregister_netdev(ndev);
		goto err_unmap;
	}

	smp_store_release(&priv->ctrl->guest_ready, 1u);
	dev_set_drvdata(&qdev->dev, priv);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_net: ready (%s mtu=%u irq=%d)\n", ndev->name, ndev->mtu, qdev->irq);
	return 0;

err_unmap:
	if (priv->ctrl)
		memunmap(priv->ctrl);
	if (priv->ring_mem)
		memunmap(priv->ring_mem);
	free_netdev(ndev);
	return ret;
}

static void qiv_net_remove(struct qiv_device *qdev)
{
	struct qiv_net_priv *priv = dev_get_drvdata(&qdev->dev);

	if (!priv)
		return;
	smp_store_release(&priv->ctrl->guest_ready, 0u);
	qiv_bus_set_device_ready(qdev, false);
	free_irq(qdev->irq, priv);
	flush_work(&priv->rx_work);
	unregister_netdev(priv->ndev);
	memunmap(priv->ctrl);
	memunmap(priv->ring_mem);
	free_netdev(priv->ndev);
}

static struct qiv_driver qiv_net_driver = {
	.driver = {
		.name = "qiv_net",
	},
	.device_id = QIV_DEV_NET,
	.probe     = qiv_net_probe,
	.remove    = qiv_net_remove,
};

static int __init qiv_net_init(void)
{
	return qiv_register_driver(&qiv_net_driver);
}
device_initcall(qiv_net_init);
