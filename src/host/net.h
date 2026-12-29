#ifndef HOST_NET_H
#define HOST_NET_H

#include <efi.h>

/*
 * Host network seam.
 *
 * The boundary between the guest NE2000 model (ne2k.c, which calls these) and
 * whatever host-side backend carries the frames.  The current backend is SLIRP
 * user-mode networking (host/net_slirp.c); an earlier revision used iPXE NIC
 * drivers, which is why the symbols were once named ipxe_net_*.
 */

/** Bring up the host network backend. */
void host_net_init(void);

/** TRUE once the backend is up and able to carry frames. */
BOOLEAN host_net_available(void);

/** MAC address presented to the guest for the host side. */
void host_net_get_mac(UINT8 mac[6]);

/**
 * Transmit a raw Ethernet frame out the host backend.
 * @param frame     Pointer to complete Ethernet frame (header + payload).
 * @param len       Length of frame in bytes.
 * @return TRUE on success.
 */
BOOLEAN host_net_tx(const void *frame, UINTN len);

/**
 * Poll the host backend for received frames.
 * If a frame is available, copies it into buf and sets *len.
 *
 * @param buf       Buffer to receive the frame (must be >= 1518 bytes).
 * @param len       On entry: buffer size.  On exit: frame length, or 0.
 * @return TRUE if a frame was returned.
 */
BOOLEAN host_net_poll(void *buf, UINTN *len);

/**
 * §net-rx-wake — 백엔드 스레드가 수신 링에 프레임을 넣은 «직후» 부르는 알림을 등록한다 (NIC 가 폴을 급하게 돌린다).
 * 알림은 백엔드 스레드에서 불린다 — 등록하는 쪽은 그 스레드에서 안전한 일만 한다.
 */
void host_net_set_rx_notify(void (*fn)(void));
void host_net_rx_notify(void);

#endif /* HOST_NET_H */
