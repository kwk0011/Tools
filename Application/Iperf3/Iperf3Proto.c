/** @file
  iperf3 wire-format helpers: cookie generation, the fixed-schema JSON
  bodies exchanged during PARAM_EXCHANGE / EXCHANGE_RESULTS, and the
  4-byte-big-endian-length-prefixed framing JSON_write()/JSON_read() use
  in the reference implementation (src/iperf_api.c).

  A full JSON parser is deliberately not implemented: the v1 TCP client
  only ever *writes* JSON (send_parameters(), send_results()) and only
  needs to *drain* the server's results JSON to stay byte-aligned on the
  control channel afterwards, per iperf_exchange_parameters()/
  iperf_exchange_results() in the reference client -- it never reads
  PARAM_EXCHANGE JSON back (only the server side does that).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Iperf3.h"

VOID
Iperf3MakeCookie (
  OUT CHAR8  Cookie[IPERF3_COOKIE_SIZE]
  )
{
  CONST CHAR8  *Charset = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  EFI_TIME     Time;
  UINT64       Seed;
  UINTN        Index;

  //
  // The cookie only has to be unique for the lifetime of this test (the
  // server compares it byte-for-byte between the control and data
  // connections -- it never re-derives it), so a time/monotonic-count
  // seeded PRNG is sufficient; it doesn't need to match iperf3's own
  // cookie algorithm.
  //
  ZeroMem (&Time, sizeof (Time));
  gRT->GetTime (&Time, NULL);

  Seed  = ((UINT64)Time.Year << 48) ^ ((UINT64)Time.Nanosecond << 16) ^
          ((UINT64)Time.Second << 8) ^ (UINT64)Time.Minute;

  {
    UINT64  MonotonicCount;
    gBS->GetNextMonotonicCount (&MonotonicCount);
    Seed ^= MonotonicCount;
  }

  for (Index = 0; Index < IPERF3_COOKIE_SIZE - 1; Index++) {
    // xorshift64
    Seed ^= Seed << 13;
    Seed ^= Seed >> 7;
    Seed ^= Seed << 17;
    Cookie[Index] = Charset[Seed % 62];
  }

  Cookie[IPERF3_COOKIE_SIZE - 1] = '\0';
}

UINTN
Iperf3BuildParamsJson (
  OUT CHAR8    *Buffer,
  IN  UINTN    BufferSize,
  IN  UINTN    DurationSeconds,
  IN  BOOLEAN  Udp,
  IN  BOOLEAN  Reverse
  )
{
  UINTN  Len;

  //
  // Verified against get_parameters() in iperf_api.c: any field not
  // present simply keeps the server's own default (server test->omit=0,
  // test->num_streams=1, test->settings->bytes=0/time-based already by
  // default), so this minimal set is sufficient for a normal
  // single-stream TCP upload test. "reverse" is only meaningful to a
  // real iperf3 server if our own server-side code also understands it
  // -- see Iperf3JsonGetBool()/Iperf3RunServer() in Iperf3Server.c.
  //
  Len = AsciiSPrint (
          Buffer,
          BufferSize,
          "{\"%a\":true,\"omit\":0,\"time\":%u,\"parallel\":1%a,\"client_version\":\"UEFI-iperf3/0.1\"}",
          Udp ? "udp" : "tcp",
          (UINT32)DurationSeconds,
          Reverse ? ",\"reverse\":true" : ""
          );

  return Len;
}

BOOLEAN
Iperf3JsonGetBool (
  IN CONST CHAR8  *Json,
  IN CONST CHAR8  *Key
  )
{
  CHAR8  Needle[64];

  AsciiSPrint (Needle, sizeof (Needle), "\"%a\":true", Key);
  return AsciiStrStr (Json, Needle) != NULL;
}

UINTN
Iperf3JsonGetUint (
  IN CONST CHAR8  *Json,
  IN CONST CHAR8  *Key,
  IN UINTN        DefaultValue
  )
{
  CHAR8        Needle[64];
  CONST CHAR8  *Pos;
  UINTN        Value;

  AsciiSPrint (Needle, sizeof (Needle), "\"%a\":", Key);

  Pos = AsciiStrStr (Json, Needle);
  if (Pos == NULL) {
    return DefaultValue;
  }

  Pos += AsciiStrLen (Needle);
  if ((*Pos < '0') || (*Pos > '9')) {
    return DefaultValue;
  }

  Value = 0;
  while ((*Pos >= '0') && (*Pos <= '9')) {
    Value = (Value * 10) + (*Pos - '0');
    Pos++;
  }

  return Value;
}

UINTN
Iperf3BuildResultsJson (
  OUT CHAR8   *Buffer,
  IN  UINTN   BufferSize,
  IN  UINT64  BytesTransferred,
  IN  UINT64  StartMs,
  IN  UINT64  EndMs,
  IN  UINT32  JitterUs,
  IN  UINT32  Packets,
  IN  UINT32  Lost
  )
{
  UINTN  Len;

  //
  // start_time/end_time are emitted as whole seconds (UEFI builds avoid
  // floating point) -- cosmetic precision loss only, the server does not
  // depend on these for the byte-count / throughput result itself.
  // "jitter" is a JSON number of seconds in the reference output
  // (cJSON_AddNumberToObject on a double); JitterUs/1e6 written out as
  // "0.NNNNNN" via integer math reproduces that without floating point.
  //
  Len = AsciiSPrint (
          Buffer,
          BufferSize,
          "{\"cpu_util_total\":0,\"cpu_util_user\":0,\"cpu_util_system\":0,"
          "\"sender_has_retransmits\":-1,\"streams\":[{\"id\":1,\"bytes\":%Lu,"
          "\"retransmits\":-1,\"jitter\":%u.%06u,\"errors\":%u,\"omitted_errors\":0,"
          "\"packets\":%u,\"omitted_packets\":0,\"start_time\":%Lu,\"end_time\":%Lu}]}",
          BytesTransferred,
          JitterUs / 1000000,
          JitterUs % 1000000,
          Lost,
          Packets,
          DivU64x32 (StartMs, 1000),
          DivU64x32 (EndMs, 1000)
          );

  return Len;
}

VOID
Iperf3UdpBuildPacketHeader (
  OUT UINT8   *Buffer,
  IN  UINT32  Sec,
  IN  UINT32  Usec,
  IN  UINT32  PacketCount
  )
{
  UINT32  Net;

  Net = SwapBytes32 (Sec);
  CopyMem (Buffer, &Net, sizeof (Net));

  Net = SwapBytes32 (Usec);
  CopyMem (Buffer + 4, &Net, sizeof (Net));

  Net = SwapBytes32 (PacketCount);
  CopyMem (Buffer + 8, &Net, sizeof (Net));
}

VOID
Iperf3UdpParsePacketHeader (
  IN  CONST UINT8  *Buffer,
  OUT UINT32       *Sec,
  OUT UINT32       *Usec,
  OUT UINT32       *PacketCount
  )
{
  UINT32  Net;

  CopyMem (&Net, Buffer, sizeof (Net));
  *Sec = SwapBytes32 (Net);

  CopyMem (&Net, Buffer + 4, sizeof (Net));
  *Usec = SwapBytes32 (Net);

  CopyMem (&Net, Buffer + 8, sizeof (Net));
  *PacketCount = SwapBytes32 (Net);
}

VOID
Iperf3GetTimeSecUsec (
  OUT UINT32  *Sec,
  OUT UINT32  *Usec
  )
{
  EFI_TIME  Time;

  ZeroMem (&Time, sizeof (Time));
  gRT->GetTime (&Time, NULL);

  //
  // Not a real Unix timestamp -- just needs to be a monotonically
  // increasing (Sec,Usec) pair at roughly the platform's actual clock
  // rate, since jitter only depends on the variation between
  // consecutive packets' transit times, not on any absolute epoch.
  // Folding Hour/Minute/Second into one counter sidesteps day/month
  // rollover handling, which a multi-second UEFI test will essentially
  // never hit.
  //
  *Sec  = ((UINT32)Time.Hour * 3600) + ((UINT32)Time.Minute * 60) + Time.Second;
  *Usec = Time.Nanosecond / 1000;
}

VOID
Iperf3JitterUpdate (
  IN OUT IPERF3_JITTER_STATE  *State,
  IN     UINT32                SentSec,
  IN     UINT32                SentUsec,
  IN     UINT32                ArrivalSec,
  IN     UINT32                ArrivalUsec
  )
{
  INT64  SentUs;
  INT64  ArrivalUs;
  INT64  TransitUs;
  INT64  D;

  SentUs    = ((INT64)SentSec * 1000000) + SentUsec;
  ArrivalUs = ((INT64)ArrivalSec * 1000000) + ArrivalUsec;
  TransitUs = ArrivalUs - SentUs;

  if (!State->HasPrev) {
    State->PrevTransitUs = TransitUs;
    State->JitterUs      = 0;
    State->HasPrev        = TRUE;
    return;
  }

  D = TransitUs - State->PrevTransitUs;
  if (D < 0) {
    D = -D;
  }

  State->PrevTransitUs = TransitUs;
  //
  // RFC 1889 A.8: jitter += (D - jitter) / 16. Integer division here
  // truncates toward zero each update, same limited-precision
  // trade-off the reference implementation's own float math makes
  // (just with a different rounding characteristic) -- not worth
  // fixed-point scaling for a v1 best-effort jitter number.
  //
  State->JitterUs += (D - State->JitterUs) / 16;
}

EFI_STATUS
Iperf3SendJson (
  IN IPERF3_TCP_CONN  *Conn,
  IN CHAR8            *Json,
  IN UINTN            JsonLen
  )
{
  EFI_STATUS  Status;
  UINT32      NetLen;

  NetLen = SwapBytes32 ((UINT32)JsonLen);

  Status = Iperf3TcpSend (Conn, (UINT8 *)&NetLen, sizeof (NetLen));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return Iperf3TcpSend (Conn, (UINT8 *)Json, JsonLen);
}

EFI_STATUS
Iperf3RecvAndDrainJson (
  IN  IPERF3_TCP_CONN  *Conn,
  OUT CHAR8            *OutBuffer  OPTIONAL,
  IN  UINTN            OutBufferSize
  )
{
  EFI_STATUS  Status;
  UINT32      NetLen;
  UINT32      Len;
  UINT8       Chunk[512];
  UINTN       Remaining;
  UINTN       ThisRead;
  UINTN       Copied;

  Status = Iperf3TcpRecv (Conn, (UINT8 *)&NetLen, sizeof (NetLen));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Len       = SwapBytes32 (NetLen);
  Remaining = Len;
  Copied    = 0;

  while (Remaining > 0) {
    ThisRead = Remaining < sizeof (Chunk) ? Remaining : sizeof (Chunk);

    Status = Iperf3TcpRecv (Conn, Chunk, ThisRead);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    if ((OutBuffer != NULL) && (Copied < OutBufferSize - 1)) {
      UINTN  ToCopy;

      ToCopy = OutBufferSize - 1 - Copied;
      if (ToCopy > ThisRead) {
        ToCopy = ThisRead;
      }

      CopyMem (OutBuffer + Copied, Chunk, ToCopy);
      Copied += ToCopy;
    }

    Remaining -= ThisRead;
  }

  if (OutBuffer != NULL) {
    OutBuffer[Copied] = '\0';
  }

  return EFI_SUCCESS;
}
