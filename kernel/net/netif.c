#include "netif.h"
#include "../drivers/rtl8139.h"

int netif_init(struct netif *iface)
{
    int rc = rtl8139_init();
    if (rc != 0) return rc;
    rtl8139_get_mac(iface->mac);
    iface->name = rtl8139_is_pcnet() ? "PCnet" : "RTL8139";
    iface->transmit = rtl8139_transmit;
    iface->poll_receive = rtl8139_poll_receive;
    iface->up = rtl8139_present();
    return iface->up ? 0 : -1;
}
