# Socket mode (protocol version 3)

Frame mode ([PROTOCOL.md](PROTOCOL.md)) makes the guest a machine on the LAN
that runs its own TCP/IP stack. Socket mode is for guests that have none, like
8-bit machines: the helper holds the TCP connections on the MiSTer's own
network stack, and the guest only moves bytes in and out of ring buffers in
the shared area. It is the "Wi-Fi modem" model, without the modem.

The area is the same 12 KB at ARM `0x3FF00000` (DDR word `0x7FE0000`). A
guest uses one mode or the other, chosen by the version byte.

## Layout

All 16-bit values are little-endian.

| Offset | Written by | Contents |
|---|---|---|
| `+0x00` | guest | `0xE7`, the area is set up |
| `+0x01` | guest | protocol version: **3** |
| `+0x0A` | helper | `0xA5` while the helper serves the area |
| `+0x0B` | helper | helper version: 3 or more for socket mode |
| `+0x18` | guest | signature `"MiSTNet"` (7 bytes) |
| `+0x1F` | guest | heartbeat: changes at least every few milliseconds |
| `+0x20` | guest | `cmd_seq`: add 1 to issue the command below (write it last) |
| `+0x21` | guest | command |
| `+0x22` | guest | socket, 0-3 |
| `+0x24` | guest | payload length, 0-127 |
| `+0x40` | guest | payload, 128 bytes (PETSCII text, see below) |
| `+0xC0` | helper | `rsp_seq`: set to `cmd_seq` when the command is done (written last) |
| `+0xC1` | helper | result: 0 OK, otherwise the error number |
| `+0xC2` | helper | message length, 0-60 |
| `+0xC4` | helper | message, 60 bytes of upper-case ASCII, e.g. `00,OK,192.168.0.90` |
| `+0x100` | | socket 0-3 descriptors, 16 bytes each, below |
| `+0x800` | guest | TX rings: socket *n* at `+0x800 + n*0x200`, 512 bytes each |
| `+0x1000` | helper | RX rings: socket *n* at `+0x1000 + n*0x800`, 2048 bytes each |

The bytes `+0x02`-`+0x09` stay 0 in socket mode, so a version 2 helper that
mistakes the area for frame mode never sees a running NIC.

### Socket descriptor (`+0x100 + n*0x10`)

| Offset | Written by | Contents |
|---|---|---|
| `+0` | helper | state: 0 closed, 1 connecting, 2 open, 3 listening, 4 end of data (the peer closed; the RX ring may still hold data), 5 error |
| `+1` | helper | error number when the state is 5 |
| `+2` | helper | `rx_head`: bytes written into the RX ring so far |
| `+4` | helper | `tx_tail`: bytes taken from the TX ring so far |
| `+8` | guest | `rx_tail`: bytes read from the RX ring so far |
| `+A` | guest | `tx_head`: bytes put into the TX ring so far |

The counters run freely and wrap at 65536. The byte for counter value *c* is
at ring offset `c mod size`. A ring holds `head - tail` bytes (mod 65536).

An 8-bit guest writes a 16-bit counter one byte at a time, **low byte
first**. The other side can then catch it between the two writes; with the
low byte first such a torn value is either right, or smaller than both the old
and the new value. The helper therefore treats any `head - tail` larger than
the ring as "no change yet" (TX) or "full" (RX), and looks again later. The
helper writes its counters with single 16-bit stores, which the guest reads
whole.

## Commands

The guest fills in the command, socket and payload, then adds 1 to `cmd_seq`.
The helper carries out one command at a time and answers by writing the
result and message, then `rsp_seq`. The guest waits for `rsp_seq == cmd_seq`;
with no helper (`+0x0A` not `0xA5`, or `+0x0B` below 3) it should give up
after about a second. Commands that need the network (connect, DNS) can take
some seconds; the helper keeps the other sockets' data moving meanwhile.

| Code | Command | Payload | Effect |
|---|---|---|---|
| 1 | CONNECT | `host:port` | TCP connection. Answered once it is open, or has failed (10 s). |
| 2 | LISTEN | `port` or `:port` | Waits for one incoming TCP connection on that port (state 3). Answered at once; the state goes to 2 when a peer connects, and the listening socket is then closed. |
| 3 | HTTPGET | a URL | Downloads with `curl -sfL` (HTTP, HTTPS, FTP...); the body arrives in the RX ring, then state 4. Answered when the first data arrives or the download ends. A failed download (curl's `-f`: HTTP 400 and up) answers 66 and the state is 5. |
| 4 | CLOSE | | Closes the socket; state 0, counters reset to 0. |
| 5 | RESOLVE | a host name | The message is `00,OK,<address>`. |
| 6 | STATUS | | The message is `00,OK,<MiSTer address>,<host name>`. |
| 7 | PING | a host name | One ping; the message is `00,OK,<ms> MS`. |
| 8 | RESET | | Closes every socket. A guest sends this when its driver starts. |

Before CONNECT, LISTEN or HTTPGET the guest must have the socket closed and
its own counters (`rx_tail`, `tx_head`) at 0; the helper starts its counters
at 0 too.

### Payload text

The payload is PETSCII as an 8-bit machine types it. The helper converts it to
ASCII the usual way: `$41`-`$5A` become lower case, `$61`-`$7A` and
`$C1`-`$DA` upper case. So `BBS.EXAMPLE.COM:23` typed in upper-case mode
becomes `bbs.example.com:23`, and a URL with capitals can be typed in
lower-case mode. Data in the rings is never converted.

### Errors

The numbers follow the Commodore disk drive's, from 60 up for the network:

| Number | Message |
|---|---|
| 0 | OK |
| 30 | SYNTAX ERROR (a payload the command cannot use) |
| 61 | BAD SOCKET (not 0-3, or not closed when it should be) |
| 62 | HOST NOT FOUND |
| 63 | CONNECTION REFUSED |
| 64 | TIMEOUT |
| 65 | NETWORK UNREACHABLE |
| 66 | DOWNLOAD FAILED |
| 67 | ADDRESS IN USE |
| 68 | CONNECTION LOST |
| 69 | NO HELPER (used by guests, never sent) |

## Data

- **Receive.** The helper reads from the connection while the RX ring has
  room, writes the bytes, then advances `rx_head`. The guest reads up to
  `rx_head` and advances `rx_tail`.
- **Send.** The guest writes bytes, then advances `tx_head`. The helper sends
  up to `tx_head` and advances `tx_tail`.
- **End.** When the peer closes, the state goes to 4 after the last byte is in
  the ring. A guest sees the end of the data when the state is 4 and
  `rx_tail == rx_head`. A connection that fails goes to state 5.

## Attaching

The helper serves a socket-mode area under the same rules as frame mode: byte
0 is `0xE7`, the signature is in place, and the heartbeat has changed within
the last second, since the last change of core. When it stops seeing beats it
closes every socket.
