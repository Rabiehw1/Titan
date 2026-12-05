#!/usr/bin/env python3
"""Builds the firmware boot test disc: ISO 9660 with PROG.BIN as the first
file of the root directory and ip.bin in the system area (sectors 0-15)."""
import io, sys
import pycdlib

ip_path, prog_path, out_path = sys.argv[1:4]
ip = open(ip_path, 'rb').read()
prog = open(prog_path, 'rb').read()
assert len(ip) <= 16 * 2048

iso = pycdlib.PyCdlib()
iso.new(interchange_level=1, sys_ident='SEGA SEGASATURN', vol_ident='TITAN_TEST')
iso.add_fp(io.BytesIO(prog), len(prog), '/0PROG.BIN;1')
buf = io.BytesIO()
iso.write_fp(buf)
iso.close()
data = bytearray(buf.getvalue())
data[0:len(ip)] = ip
open(out_path, 'wb').write(data)
print(f'{out_path}: {len(data)} bytes, program {len(prog)} bytes')
