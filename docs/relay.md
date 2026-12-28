# The relay

Games over the internet without opening a port: every computer connects out to a relay server, which
passes messages between the host of a room and its members. The relay knows nothing of the game and
looks into no message. `annokit/net/relay.hpp` is the game's side, `annokit/net/relay_server.hpp` the
server, `programs/relay` the server as a program.

## Running one

```sh
cmake --preset release && cmake --build --preset release --target annokit_relay
build/release/programs/relay/annokit-relay --key relay.key --name relay.example.org
```

It listens on UDP port 16022 (`--port`), over IPv4, and prints the address that games need:
`relay.example.org:16022/<public key>`. The key file is made on the first start. Keep it: with
another key the games' address is no longer right. Keep it secret: whoever has it can pose as this
relay. Every ten minutes the relay logs a few counts, never addresses or codes.

As a service of systemd, without any rights but its port and its key:

```ini
[Service]
ExecStart=/usr/local/bin/annokit-relay --key ${STATE_DIRECTORY}/relay.key --name relay.example.org
DynamicUser=yes
StateDirectory=annokit-relay
Restart=on-failure
MemoryMax=1G
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateDevices=yes
ProtectKernelTunables=yes
ProtectKernelModules=yes
ProtectControlGroups=yes
RestrictAddressFamilies=AF_INET
MemoryDenyWriteExecute=yes
SystemCallFilter=@system-service
CapabilityBoundingSet=

[Install]
WantedBy=multi-user.target
```

Measured on one computer: 60 rooms with 4 computers each, 20 messages a second per computer and
direction, take about a tenth of a processor core and 7 MB of memory.

## Layers

| Layer | What it does |
|---|---|
| UDP, ENet | Reliable, ordered messages |
| Address proof (`AddressProof::Required`) | Ahead of ENet: a computer shows that it receives what is sent to its address |
| `secure_connect`, `secure_listen` | Encrypts and authenticates every message, and the server by its key |
| Relay protocol (`src/relay_protocol.hpp`) | Rooms, pieces of messages, flow control |

**Rooms.** The host opens a room and gets its code of 8 characters (40 random bits), which the others
join with. Everyone also gets a ticket of 128 bits. The host names a successor; once the host is gone,
that member's ticket, or the host's own, takes the room over under the same code. A room without a
host is kept for a minute.

**Restart.** A member's ticket is random. A host's holds how often the room changed hands and 96 bits
that only the relay's key can make from that and the code. So a relay started again with the same key
file knows the host of a room without having stored any: the host comes back by itself, and the others
join again with the code. For its first minute the relay answers unknown codes with "the host is
away". Should an earlier host come back first, the later one still gets the room.

**Flow control.** Between the host and one member at most 128 KiB are on their way in each direction.
Larger messages travel in pieces of 8 KiB, and all large messages of a computer together stay within
128 KiB too, so a small message never queues behind more than that. The relay slows a room down to
its data rate by holding back acknowledgements.

## Threats

What an attacker might want, and what stands against it. "Tested" names tests in `tests/unit`.

| Threat | Answer |
|---|---|
| Reading or changing a game in between, or posing as the relay | X25519 with fresh keys on both sides and the relay's key known beforehand, XChaCha20-Poly1305 for every message; a changed message breaks the link (tested) |
| Recorded traffic and a key stolen later | The fresh keys are gone, so it stays unreadable |
| Using the relay to flood others under a false address | It answers an unproven address with 24 bytes to its 64, once per packet |
| Filling the relay's places from false addresses | Nothing is stored before the address is proven, and ENet does not see the packet (tested) |
| Filling them from real addresses | 32 connections, 4 rooms and 20 new rooms or wrong codes per minute for each address; 10 s to say what one wants. Many real addresses at once still can: that takes the provider's protection |
| Guessing codes | 2^40 codes, 20 wrong ones per minute and address (not counted in the minute after a start); a game's own password comes on top |
| Taking over a room | Only with the ticket of the host or its named successor; an earlier host's is void, also after a restart once the later host is back (tested) |
| Exhausting memory | Windows of 128 KiB, checked by the relay; limits for rooms, members, packets and waiting data (tested) |
| Using up the server's traffic | 4 MiB/s per room; the provider's limits beyond that |
| Malformed messages to the relay or to a game | Bounded readers; who sends nonsense is hung up on (tested with random data under the sanitizers) |
| Learning players' addresses | Only the relay sees them, and neither logs nor passes them on. A host gets a tag per room that tells its members' addresses apart, to keep someone it sent away from coming back |
| Breaking in through the program | No file is read but the key, no other program run; the service above has no rights |

Known limits:

- The relay's operator could read the games that run through it: the encryption ends there.
- ENet's own headers are not authenticated. Somebody who sees or guesses a connection's address and
  port can break it, not read or change it; the game then connects again.
- Anybody who knows the relay's address may open rooms. A public relay needs admission by tickets of
  a lobby service, which this one does not have yet.
- A restart breaks every connection for a moment. A game whose host is gone too by then cannot be
  carried on under its code: only a host's ticket outlives the relay, not the successor's.
