/* Minimal TCP probe/bind helpers for the host distribution tools. */
#ifndef NET_UTIL_H
#define NET_UTIL_H

/* Initialise the platform socket layer (Winsock on Windows). Call once. */
void wc3_net_startup(void);

/* Try to connect to a numeric IPv4/IPv6 address with optional %zone.
 * Returns 1 when the connection succeeds, 0 otherwise. */
int wc3_net_probe_addr(const char *candidate, int port, double timeout_sec);

/* Return 1 when 127.0.0.1:<port> accepts a connection within timeout_sec. */
int wc3_net_probe_loopback(int port, double timeout_sec);

/* Bind 127.0.0.1:0, read the chosen port and close the socket.
 * Returns 0 and stores the port, or -1 on failure. */
int wc3_net_free_loopback_port(int *port_out);

#endif /* NET_UTIL_H */
