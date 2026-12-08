// SPDX-License-Identifier: 0BSD OR CC0-1.0
program protocheck;

{ Round-trips the messages generated from game.pidl, to prove lanterngen's
  Encode/Decode bodies and the dispatch reader work. Run "make gen" first to
  produce examples/GameProto.pas, then "make check-proto" builds and runs this. }

{$mode objfpc}{$H+}

uses
  LanternWire, GameProto;

var
  fails: LongInt = 0;

procedure Check(cond: Boolean; const what: string);
begin
  if cond then
    writeln('  ok   ', what)
  else begin
    writeln('  FAIL ', what);
    Inc(fails);
  end;
end;

procedure TestJoin;
var
  nm: array[0 .. 3] of Byte = ($41, $42, $43, $44);   { "ABCD" }
  buf: array[0 .. 63] of Byte;
  m, g: JoinReq;
  n: SizeInt;
begin
  writeln('JoinReq round-trip:');
  FillChar(m, SizeOf(m), 0);
  m.name.P := @nm[0];
  m.name.N := 4;
  m.version := 7;
  m.wantTeam := 2;

  n := EncodeJoinReq(buf, SizeOf(buf), m);
  Check(n > 0, 'encode returns a positive length');
  Check(DecodeJoinReq(buf, n, g), 'decode succeeds');
  Check((g.name.N = 4) and (g.name.P[0] = $41) and (g.name.P[3] = $44),
        'string decodes as a view into the buffer');
  Check(g.version = 7, 'version round-trips');
  Check(g.wantTeam = 2, 'wantTeam round-trips');
  writeln;
end;

procedure TestVariant;
var
  st: array[0 .. 2] of Byte = ($10, $20, $30);
  buf: array[0 .. 63] of Byte;
  m, g: ServerMsg;
  n: SizeInt;
begin
  writeln('ServerMsg (Snapshot arm) round-trip:');
  FillChar(m, SizeOf(m), 0);
  m.tick := LongWord($DEADBEEF);
  m.kind := Snapshot;
  m.players := 5;
  m.state.P := @st[0];
  m.state.N := 3;

  n := EncodeServerMsg(buf, SizeOf(buf), m);
  Check(n > 0, 'encode returns a positive length');
  Check(DecodeServerMsg(buf, n, g), 'decode succeeds');
  Check(g.tick = LongWord($DEADBEEF), 'tick round-trips');
  Check(g.kind = Snapshot, 'discriminant selects the Snapshot arm');
  Check(g.players = 5, 'players round-trips');
  Check((g.state.N = 3) and (g.state.P[2] = $30), 'bytes decodes as a view');
  writeln;
end;

procedure TestSkipUnknown;
var
  buf: array[0 .. 63] of Byte;
  c: TWireCursor;
  g: JoinReq;
begin
  writeln('Forward compatibility (reader skips an unknown tag):');
  { Hand-roll a frame as if a newer writer added field tag 9 (a u32) between
    version and wantTeam. The old reader must skip tag 9 and still read the
    fields it knows. }
  WireInit(c, @buf[0], SizeOf(buf));
  WirePutU16(c, (2 shl 3) or 1);  WirePutU16(c, 7);            { version=7  }
  WirePutU16(c, (9 shl 3) or 2);  WirePutU32(c, $11223344);   { unknown u32 }
  WirePutU16(c, (3 shl 3) or 0);  WirePutU8(c, 4);            { wantTeam=4  }
  Check(not c.Err, 'frame built');
  Check(DecodeJoinReq(buf, c.Pos, g), 'decode tolerates the unknown tag');
  Check(g.version = 7, 'known field before the unknown tag is read');
  Check(g.wantTeam = 4, 'known field after the unknown tag is read');
  writeln;
end;

procedure TestDispatch;
var
  body: array[0 .. 63] of Byte;
  frame: array[0 .. 63] of Byte;
  m: ServerMsg;
  disp: TProtocolMsg;
  n: SizeInt;
begin
  writeln('Dispatch reader:');
  FillChar(m, SizeOf(m), 0);
  m.tick := 42;
  m.kind := Bye;
  m.reason := 99;
  n := EncodeServerMsg(body, SizeOf(body), m);

  frame[0] := 2;                    { leading dispatch tag for ServerMsg }
  Move(body[0], frame[1], n);
  Check(DecodeProtocol(frame, n + 1, disp), 'dispatch decode succeeds');
  Check(disp.Which = 2, 'leading tag selects ServerMsg');
  Check((disp.AsServerMsg.kind = Bye) and (disp.AsServerMsg.reason = 99),
        'the dispatched body decodes');
  writeln;
end;

begin
  writeln('== Lantern protocol round-trip ==');
  writeln;
  TestJoin;
  TestVariant;
  TestSkipUnknown;
  TestDispatch;
  if fails = 0 then
    writeln('All round-trip checks passed.')
  else begin
    writeln(fails, ' check(s) FAILED.');
    halt(1);
  end;
end.
