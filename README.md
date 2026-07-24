# Iperf3Pkg

A UEFI port of an iperf3-compatible network throughput tester, built as
an EDK2 package. Single-stream TCP and UDP, client and server, normal
and reverse (`-R`) — wire-compatible with a standard iperf3 (`-c` / `-s`)
on the other end.

## Usage

```
Iperf3.efi -c <server-ipv4> [-p <port>] [-t <seconds>] [-u] [-R]
Iperf3.efi -s [-p <port>]
```

- `-c <addr>` — client mode, upload test against a real iperf3 server
- `-s` — server mode (receiver by default), serves one test at a time
  forever; matches whatever protocol/direction each client requests
- `-u` — UDP instead of TCP for the data connection (default 1 Mbit/s)
- `-R` — reverse mode: server sends, client receives
- `-p <port>` — port (default 5201)
- `-t <secs>` — client test duration (default 10)

v1 scope: single stream only (no `-P`). Protocol details (state
machine, cookie framing, UDP packet header, jitter calculation) were
verified against the esnet/iperf3 3.16 reference source.

## Building

Requires an EDK2 workspace (this package expects to sit alongside
`MdePkg`, `ShellPkg`, etc. as a sibling package). With `edksetup.sh`
sourced and `Iperf3Pkg/Iperf3Pkg.dsc` as `ACTIVE_PLATFORM`:

```
build -p Iperf3Pkg/Iperf3Pkg.dsc -a X64 -t GCC -b DEBUG
```

## Layout

- `Iperf3Pkg.dec` / `Iperf3Pkg.dsc` — EDK2 package/platform description
- `Application/Iperf3/`
  - `Iperf3.c` — entry point, CLI argument parsing
  - `Iperf3Client.c` — client control flow (control handshake + data phase)
  - `Iperf3Server.c` — server control flow (accept loop, one test at a time)
  - `Iperf3Proto.c` — wire-format helpers (cookie, JSON, UDP packet header, jitter)
  - `NetTcp4.c` / `NetUdp4.c` — blocking/async wrappers around
    `EFI_TCP4_PROTOCOL` / `EFI_UDP4_PROTOCOL`

## Known v1 limitations

- Single stream only (no `-P`)
- No IPv6
- Server handles one client/test at a time (no concurrency)
- UDP jitter precision depends on the platform's runtime clock resolution
