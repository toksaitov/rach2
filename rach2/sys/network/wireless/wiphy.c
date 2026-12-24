/* Register radios as Ethernet interfaces and keep station state and carrier. */
#include "wiphy.h"
#include "data.h"
#include "sta.h"
#include "wsim.h"
#include "nl80211.h"
#include "../../klog.h"
#include "../ethernet/ethernet.h"
#include "../net.h"
#include "../netconf.h"
#include "../socket/netlink.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/kstd.h"
#include "../../lib/rcu.h"
#include "../../mm/kheap.h"
#include "../../proc/wait_queue.h"

/* Changed under the station's lock, so that a reader needs that lock, or a read
 * section of RCU, after which an unregistered station is freed
 * (`wlan_unregister_radio`). */
static struct wlan *radios[WLAN_MAX_RADIOS];
static unsigned next_phy;
static wlan_event_fn event_handler;
static wait_queue_t request_wq; /* a request ended */

/* A request to take the interface down, which the worker runs, linked on its
 * radio from the call until its caller resumes, on whose stack it is. */
struct wlan_request {
    struct wlan_work work; /* first: wlan_down_run finds the record from it */
    struct wlan_request *next;
    int done; /* the way down has run */
    int gone; /* removal ran it: the radio is freed or going */
};

/** Install the server's event consumer; the station's lock is held. */
void wlan_set_event_handler(wlan_event_fn handler)
{
    event_handler = handler;
}

/** Dispatch a worker event while borrowing the event and its frame. */
void wlan_event(struct wlan *wlan, const struct wlan_event *event)
{
    if (event_handler && wlan && !wlan->removing)
        event_handler(wlan, event);
}

/** Route an IRQ hardware-scan completion to this radio's worker record. */
void wlan_radio_scan_done(struct wlan_radio *radio, int aborted)
{
    if (radio && radio->wlan)
        wlan_scan_hw_done(&radio->wlan->scan, aborted);
}

/** Return the nth registered station, under the station's lock or for as long
 * as the caller's read section of RCU. */
struct wlan *wlan_at(unsigned n)
{
    struct wlan *wlan;
    unsigned i;

    for (i = 0; i < WLAN_MAX_RADIOS; ++i) {
        wlan = rcu_dereference(struct wlan, radios[i]);
        if (wlan && !wlan->removing && n-- == 0)
            return wlan;
    }
    return 0;
}

/** Find a radio by its stable phy number, as wlan_at. */
struct wlan *wlan_by_index(unsigned index)
{
    struct wlan *wlan;
    unsigned i;

    for (i = 0; i < WLAN_MAX_RADIOS; ++i) {
        wlan = rcu_dereference(struct wlan, radios[i]);
        if (wlan && !wlan->removing && wlan->radio->index == index)
            return wlan;
    }
    return 0;
}

/** Find the station whose Ethernet interface is nd, as wlan_at. */
struct wlan *wlan_from_netdev(const struct netdev *nd)
{
    struct wlan *wlan;
    unsigned i;

    for (i = 0; i < WLAN_MAX_RADIOS; ++i) {
        wlan = rcu_dereference(struct wlan, radios[i]);
        if (wlan && !wlan->removing && &wlan->netdev == nd)
            return wlan;
    }
    return 0;
}

/** Enqueue through the data worker without sleeping: the caller is in a
 * bracket. What it reads of the station the worker may change meanwhile: a
 * frame that passes the port as it closes is judged again before it is sent
 * (data_send_tx). */
static int wireless_tx(void *dev, const uint8_t *data, uint16_t len)
{
    struct wlan *wlan = dev;
    uint16_t protocol;

    if (!data || len < ETH_HDR_SIZE || len > ETH_HDR_SIZE + ETH_MTU)
        return NETDEV_TX_DROPPED;
    protocol = (uint16_t)((unsigned)data[12] << 8 | data[13]);
    if (!wlan->netdev.up || !wlan_port_allowed(wlan, protocol) || !wlan->tx_ethernet)
        return NETDEV_TX_DROPPED;
    return wlan->tx_ethernet(wlan, data, len) == 0 ? NETDEV_TX_OK : NETDEV_TX_DROPPED;
}

/** Report association as carrier, independently of authorization. */
static int wireless_link(void *dev, struct netdev_link *out)
{
    const struct wlan *wlan = dev;

    out->up =
        wlan->started && !wlan->blocked && !wlan->removing && wlan->state >= WLAN_STA_ASSOCIATED;
    out->mbps = 0;
    out->full_duplex = 0;
    return 1;
}

/** Stop at shutdown, which runs in process context without net_lock. */
static void wireless_stop(void *dev)
{
    wlan_lock();
    wlan_stop(dev);
    wlan_unlock();
}

/** Run the way down in `req`: end a scan, deauthenticate, sending the frame,
 * and stop the radio; then wake the caller. */
static void wlan_down(struct wlan_request *req)
{
    struct wlan *wlan = req->work.wlan;

    if (wlan_scan_running(&wlan->scan)) {
        (void)wlan_scan_abort(&wlan->scan);
        wlan_scan_go_home(&wlan->scan); /* the deauthentication must reach the AP */
    }
    wlan_sta_leave(wlan, 1);
    wlan_stop(wlan);
    req->done = 1;
    wq_wake_all(&request_wq);
}

/** The way down on the worker. */
static void wlan_down_run(struct wlan_work *work)
{
    wlan_down((struct wlan_request *)work);
}

/** Whether the way down in request arg has run. */
static int wlan_down_done(void *arg)
{
    return ((const struct wlan_request *)arg)->done;
}

/** Take request req off its radio's list; the station's lock is held. */
static void wlan_request_unlink(struct wlan *wlan, struct wlan_request *req)
{
    struct wlan_request **link;

    for (link = &wlan->requests; *link; link = &(*link)->next)
        if (*link == req) {
            *link = req->next;
            return;
        }
}

/** Whether `wlan` is still the station of the interface `index`, for a call
 * that slept with nothing that keeps it; the station's lock is held. */
static int wlan_kept(const struct wlan *wlan, int index)
{
    unsigned i;

    for (i = 0; i < WLAN_MAX_RADIOS; ++i)
        if (radios[i] == wlan)
            return !wlan->removing && wlan->netdev.index == index;
    return 0;
}

/** The way up: start the radio, unless the switch blocks it, also when the
 * block comes while the driver's start sleeps. */
static int wlan_up(struct wlan *wlan)
{
    int rc;

    if (wlan->soft_blocked || wlan->hw_blocked)
        return -ERFKILL;
    if (wlan_work_start() != 0)
        return -ENOMEM;
    rc = wlan_start(wlan);
    if (rc == -ERFKILL)
        rc = 0;
    if (rc == 0 && (wlan->soft_blocked || wlan->hw_blocked)) {
        wlan_stop(wlan);
        rc = -ERFKILL;
    }
    return rc;
}

/** The way down on the worker, waited for without the station's lock, or,
 * with no worker or a block applied, the radio's stop alone, here. */
static int wlan_ask_down(struct wlan *wlan)
{
    struct wlan_request req;

    k_memset(&req, 0, sizeof(req));
    req.work.wlan = wlan;
    req.work.run = wlan_down_run;
    if (wlan->blocked || wlan_work_start() != 0 || wlan_queue_work(&req.work, 0) != 0) {
        wlan_stop(wlan);
        return 0;
    }
    req.next = wlan->requests;
    wlan->requests = &req;
    wlan_unlock();
    (void)wq_wait_event_nointr(&request_wq, wlan_down_done, &req);
    wlan_lock();
    if (req.gone)
        return -ENODEV;
    wlan_request_unlink(wlan, &req);
    return 0;
}

/**
 * Start the radio as its interface comes up, and leave the network and stop
 * it as the interface goes down, as cfg80211 does on dev_open and dev_close.
 * The switch's blocks refuse the way up with -ERFKILL, as Linux's do. A
 * release whose block the worker has not yet cleared lets the interface up,
 * and the worker starts the radio as it clears the block, so that an up
 * which follows the release's CHANGE event at once is not lost. A worker that
 * failed to start is made again first: without one the interface stays down
 * with -ENOMEM. The way down stops the radio itself, instead of waiting, when
 * there is no worker or the block is applied: the block has left the network
 * already, and its worker closes the interface through here.
 *
 * Process context without net_lock, with the configuration's lock, which keeps
 * the interface; takes the station's lock. Returns 0, -ENOMEM, -ERFKILL, the
 * driver's error from its start, or -ENODEV when the radio's removal began
 * while this slept.
 */
static int wireless_set_up(void *dev, int up)
{
    struct wlan *wlan = dev;
    int index = wlan->netdev.index, rc;

    if (wlan->removing)
        return 0;
    wlan_lock();
    if (!wlan_kept(wlan, index))
        rc = -ENODEV;
    else
        rc = up ? wlan_up(wlan) : wlan_ask_down(wlan);
    wlan_unlock();
    return rc;
}

static const struct netdev_ops wireless_ops = {
    "wireless", 0, wireless_tx, wireless_stop, wireless_link, 0, 0, 0, wireless_set_up};

int wlan_netdev_is(const struct netdev *nd)
{
    return nd && nd->ops == &wireless_ops;
}

/** Close the interface of a blocked station from the worker, without the
 * station's lock, which `wireless_set_up` takes in it. The station stays:
 * removal waits for the record that runs this (`wlan_cancel_work`). The worker
 * does not wait for the configuration's lock, since whoever has it may wait for
 * the worker to run a way down (`wlan_ask_down`): -EAGAIN when it is taken,
 * for the caller to try again later. */
static int wlan_close(struct wlan *wlan)
{
    int rc = -EAGAIN;

    wlan_unlock();
    if (net_config_trylock()) {
        rc = netconf_set_up(&wlan->netdev, 0);
        net_config_unlock();
    }
    wlan_lock();
    return rc;
}

/** Queue the block's application for the tick `due`, or at once for 0: the
 * first record, or the second when the first is pending or running, so that a
 * change the running one has passed is not lost: the queue's lock orders it
 * after the change. IRQ-safe. */
static void wlan_rfkill_queue(struct wlan *wlan, uint64_t due)
{
    if (wlan_queue_work(&wlan->rfkill_work[0], due) == -EBUSY)
        (void)wlan_queue_work(&wlan->rfkill_work[1], due);
}

/**
 * Apply on the worker the block the switch and the driver ask for, as
 * Linux's cfg80211_rfkill_set_block does. A block aborts a scan, which then
 * reports its abort, has the station leave without a frame, stops the radio
 * and closes the interface, so that wpa_supplicant sees IFF_UP fall over
 * rtnetlink and stops scanning; the interface's way down finds the block
 * applied and stops nothing more, so the worker does not wait for itself.
 * The release starts the radio only when an up came between the release
 * and this call, or the release came while the stop slept and the
 * interface is still up; otherwise the interface stays down until
 * wpa_supplicant, told by the switch's CHANGE event, brings it up. Loops
 * until the block applied is the one asked for, with the interface down
 * while blocked, since either may change while the driver's stop or start
 * sleeps. While a change of the configuration is under way the interface is
 * closed a tick later.
 */
static void wlan_rfkill_apply(struct wlan_work *work)
{
    struct wlan *wlan = work->wlan;
    unsigned want, resume;
    int rc;

    for (;;) {
        want = wlan->soft_blocked || wlan->hw_blocked;
        if (wlan->removing)
            return;
        if (want && (!wlan->blocked || wlan->netdev.up)) {
            if (wlan_scan_running(&wlan->scan))
                (void)wlan_scan_abort(&wlan->scan);
            wlan_sta_leave(wlan, 0);
            wlan_stop(wlan);
            wlan->blocked = 1;
            if (!wlan->soft_blocked && !wlan->hw_blocked) {
                /* Released while the stop slept: the release's up found the
                 * interface up and did nothing, so start the radio. */
                if (wlan->netdev.up)
                    wlan->resume = 1;
                continue;
            }
            rc = wlan_close(wlan);
            if (rc == -EAGAIN && !wlan->removing)
                wlan_rfkill_queue(wlan, tick_count() + 1);
            if (rc != 0)
                return;
        } else if (!want && wlan->blocked) {
            resume = wlan->resume;
            wlan->blocked = 0;
            wlan->resume = 0;
            if (resume)
                (void)wlan_start(wlan);
        } else {
            return;
        }
    }
}

/** The switch's soft block, from /dev/rfkill or sysfs; the worker applies
 * it. Process context under the mutex of the switches, which orders two of
 * them; the station's lock is not taken, since a radio registers its switch
 * with that lock held. */
static int wlan_rfkill_set_block(void *data, int blocked)
{
    struct wlan *wlan = data;

    wlan->soft_blocked = blocked ? 1u : 0u;
    wlan_rfkill_queue(wlan, 0);
    return 0;
}

static const struct rfkill_ops wlan_rfkill_ops = {wlan_rfkill_set_block};

/** Record the driver's hard block on the switch and queue its application. */
void wlan_radio_rfkill(struct wlan_radio *radio, int blocked)
{
    struct wlan *wlan = radio ? radio->wlan : 0;

    if (!wlan || wlan->removing)
        return;
    wlan->hw_blocked = blocked ? 1u : 0u;
    (void)rfkill_set_hw_state(wlan->rfkill, blocked);
    wlan_rfkill_queue(wlan, 0);
}

/** Return whether name is a radio's name: 1 to 31 letters, digits, '_'
 * and '-'. */
static int radio_name_valid(const char *name)
{
    unsigned i;
    char c;

    if (!name || !name[0])
        return 0;
    for (i = 0; name[i]; ++i) {
        c = name[i];
        if (i == 31 || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

/** Return whether band has channels and rates within their bounds, no two
 * channels sharing a number or a frequency and no rate zero. */
static int band_valid(const struct wlan_band *band)
{
    unsigned i, j;

    if (!band->n_channels || band->n_channels > WLAN_RADIO_MAX_CHANNELS || !band->n_rates ||
        band->n_rates > WLAN_RADIO_MAX_RATES)
        return 0;
    for (i = 0; i < band->n_channels; ++i)
        for (j = 0; j < i; ++j)
            if (band->channels[i].number == band->channels[j].number ||
                band->channels[i].frequency == band->channels[j].frequency)
                return 0;
    for (i = 0; i < band->n_rates; ++i)
        if (!band->rates[i])
            return 0;
    return 1;
}

/** Return whether radio may be registered: every operation set, a valid
 * name and band, no wlan yet, and a unicast MAC address that is not zero. */
static int radio_valid(const struct wlan_radio *radio)
{
    const uint8_t *mac;

    if (!radio || !radio->ops || !radio->ops->start || !radio->ops->stop || !radio->ops->config ||
        !radio->ops->tx || radio->wlan)
        return 0;
    mac = radio->mac;
    if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]))
        return 0;
    return radio_name_valid(radio->name) && band_valid(&radio->band);
}

/** Undo the registration of `wlan` that failed with `rc`, whose switch is
 * withdrawn: a write of /dev/rfkill may have queued its records already, so the
 * station, marked as going, is the caller's to free once it has given up the
 * lock that they take. */
static int radio_fail(struct wlan *wlan, struct wlan **failed, int rc)
{
    wlan->removing = 1;
    rfkill_unregister(wlan->rfkill);
    *failed = wlan;
    return rc;
}

/** `wlan_register_radio` under the configuration's lock and the station's.
 * `*failed` is a station for the caller to free (`radio_fail`), or NULL. */
static int radio_add(struct wlan_radio *radio, struct wlan **out, struct wlan **failed)
{
    struct wlan *wlan;
    unsigned i, slot;
    int rc;
    char phy[8];

    if (!out)
        return -EINVAL;
    *out = 0;
    if (!radio_valid(radio))
        return -EINVAL;
    for (slot = 0; slot < WLAN_MAX_RADIOS && radios[slot]; ++slot) {
    }
    if (slot == WLAN_MAX_RADIOS || next_phy > 999)
        return -ENOSPC;
    wlan = kzalloc(sizeof(*wlan));
    if (!wlan)
        return -ENOMEM;
    wlan->radio = radio;
    wlan->band = radio->band;
    wlan_reg_apply(&wlan->band, radio->country);
    wlan->netdev.ops = &wireless_ops;
    wlan->netdev.dev = wlan;
    wlan->netdev.pci_key = -1;
    wlan->netdev.mtu = ETH_MTU;
    wlan->netdev.ns_local = 1;
    k_memcpy(wlan->netdev.mac, radio->mac, 6);
    k_memcpy(wlan->netdev.name, "wlan", 4);
    k_itoa((int)next_phy, wlan->netdev.name + 4, 4, 10, 0);
    rc = wlan_work_start();
    if (rc < 0) {
        kfree(wlan);
        return rc;
    }
    k_memcpy(phy, "phy", 3);
    k_itoa((int)next_phy, phy + 3, 4, 10, 0);
    /* A write of /dev/rfkill may ask for a block as soon as the switch is
     * registered: its records are ready, and its word stands. */
    for (i = 0; i < 2; ++i) {
        wlan->rfkill_work[i].wlan = wlan;
        wlan->rfkill_work[i].run = wlan_rfkill_apply;
    }
    wlan->soft_blocked = WLAN_SOFT_UNSET;
    rc = rfkill_register(phy, RFKILL_TYPE_WLAN, (int)next_phy, &wlan_rfkill_ops, wlan,
                         &wlan->rfkill);
    if (rc < 0) {
        kfree(wlan);
        return rc;
    }
    (void)arch_atomic_cmpxchg(&wlan->soft_blocked, WLAN_SOFT_UNSET,
                              (uint32_t)rfkill_soft_blocked(wlan->rfkill));
    wlan->blocked = wlan->soft_blocked;
    wlan_bss_init(&wlan->bss_table);
    wlan_scan_attach(&wlan->scan, wlan, wlan_event, radio, &wlan->band, &wlan->bss_table);
    rc = wlan_data_attach(wlan, wlan_event);
    if (rc < 0)
        return radio_fail(wlan, failed, rc);
    rc = wlan_sta_attach(wlan);
    if (rc < 0) {
        wlan_data_detach(wlan);
        return radio_fail(wlan, failed, rc);
    }
    rc = netdev_register(&wlan->netdev);
    if (rc < 0) {
        wlan_sta_detach(wlan);
        wlan_data_detach(wlan);
        return radio_fail(wlan, failed, rc);
    }
    radio->index = next_phy++;
    radio->wlan = wlan;
    radios[slot] = wlan;
    *out = wlan;
    return 0;
}

/** Validate and register a borrowed radio, leaving it down on success. */
int wlan_register_radio(struct wlan_radio *radio, struct wlan **out)
{
    struct wlan *failed = 0;
    int rc;

    net_config_lock();
    wlan_lock();
    rc = radio_add(radio, out, &failed);
    wlan_unlock();
    net_config_unlock();
    if (failed) {
        wlan_cancel_work(&failed->rfkill_work[0]);
        wlan_cancel_work(&failed->rfkill_work[1]);
        kfree(failed);
    }
    return rc;
}

/** Start an unblocked radio in process context without net_lock. */
int wlan_start(struct wlan *wlan)
{
    int rc;

    if (!wlan || wlan->removing)
        return -ENODEV;
    if (wlan->blocked) {
        wlan->resume = 1;
        return -ERFKILL;
    }
    if (wlan->started)
        return 0;
    rc = wlan->radio->ops->start(wlan->radio);
    if (!rc)
        wlan->started = 1;
    return rc;
}

/** Commit a state and borrowed BSS after the driver accepts the change, and
 * let the data path follow it. */
int wlan_set_state(struct wlan *wlan, enum wlan_sta_state state, struct wlan_bss *bss)
{
    enum wlan_sta_state old;
    int rc;

    if (!wlan || state < WLAN_STA_NONE || state > WLAN_STA_AUTHORIZED ||
        (state >= WLAN_STA_ASSOCIATED && (!bss || !wlan->started || wlan->blocked)))
        return -EINVAL;
    if (wlan->radio->ops->sta_state) {
        rc = wlan->radio->ops->sta_state(wlan->radio, bss, wlan->state, state);
        if (rc && state != WLAN_STA_NONE)
            return rc;
    }
    old = wlan->state;
    wlan->bss = bss;
    wlan->state = state;
    wlan->frequency = bss ? bss->frequency : 0;
    wlan_data_state(wlan, bss, old, state);
    netdev_carrier_changed(&wlan->netdev);
    return 0;
}

/** Stop the radio and clear carrier, authorization and the data path's
 * connection and keys; safe twice. */
void wlan_stop(struct wlan *wlan)
{
    if (!wlan)
        return;
    wlan->resume = 0;
    wlan->state = WLAN_STA_NONE;
    wlan->bss = 0;
    wlan->frequency = 0;
    wlan_data_disconnect(wlan_data_of(wlan));
    if (wlan->started) {
        wlan->started = 0;
        wlan->radio->ops->stop(wlan->radio);
    }
    netdev_carrier_changed(&wlan->netdev);
}

/**
 * Stop and drain a radio, withdraw its interface and free station storage.
 * The ways down not yet run are run here, and their callers, once they have
 * the station's lock again, touch nothing of the radio. The switch's records
 * are cancelled without that lock, since the one that runs may wait for it
 * (`wlan_close`); with it no other callback runs, so the rest of the station
 * goes in one hold. The interface is withdrawn between holds, because its
 * routes and neighbours need no station and the configuration's lock, which
 * the withdrawal needs, comes before the station's. The caller does not have
 * that lock.
 */
void wlan_unregister_radio(struct wlan *wlan)
{
    struct wlan_request *req;
    unsigned i;

    if (!wlan || wlan->removing)
        return;
    wlan_lock();
    wlan->removing = 1;
    for (req = wlan->requests; req; req = req->next) {
        req->gone = 1;
        wlan_cancel_work(&req->work);
        if (!req->done)
            wlan_down(req);
    }
    wlan->requests = 0;
    wlan_unlock();
    rfkill_unregister(wlan->rfkill);
    wlan_cancel_work(&wlan->rfkill_work[0]);
    wlan_cancel_work(&wlan->rfkill_work[1]);
    wlan_lock();
    wlan_sta_detach(wlan);
    if (wlan->scan.state == WLAN_SCAN_HARDWARE && wlan->radio->ops->scan_cancel)
        wlan->radio->ops->scan_cancel(wlan->radio);
    wlan_stop(wlan);
    wlan_scan_detach(&wlan->scan);
    if (wlan->quiesce)
        wlan->quiesce(wlan);
    wlan_data_detach(wlan);
    wlan_unlock();
    net_config_lock();
    netdev_withdraw(&wlan->netdev);
    net_config_unlock();
    wlan_lock();
    for (i = 0; i < WLAN_MAX_RADIOS; ++i)
        if (radios[i] == wlan)
            radios[i] = 0;
    wlan->radio->wlan = 0;
    wlan_bss_destroy(&wlan->bss_table);
    wlan_unlock();
    synchronize_rcu();
    kfree(wlan);
}

/** Copy the counters, some of which may move meanwhile, without retaining
 * pointers. */
void wlan_get_counters(const struct wlan *wlan, struct wlan_counters *out)
{
    if (wlan && out)
        *out = wlan->counters;
}

/* The registry's calls the software radio makes. */
static const struct wsim_station wsim_calls = {wlan_register_radio, wlan_unregister_radio,
                                               wlan_radio_rx, wlan_radio_tx_status};

int wlan_init(void)
{
    int rc = nl80211_init();

    if (rc) {
        klog(KLOG_ERR, "wlan", "nl80211: not registered: error %d", rc);
    }
    return wsim_attach(&wsim_calls);
}
