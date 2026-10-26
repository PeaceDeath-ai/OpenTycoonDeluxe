#!/usr/bin/env python3
"""
Autonomous BaNaNaS CDN fetcher & NewGRF header inspector for OpenTycoonDeluxe.
"""
import hashlib
import io
import os
import socket
import struct
import tarfile
import urllib.request


def parse_grf_header(filepath):
    """Parse NewGRF container v1/v2 header, extracting GRFID and precise data-section MD5."""
    with open(filepath, "rb") as f:
        data = f.read()
    flen = len(data)
    cont_ver = 1
    if len(data) >= 14 and data[0] == 0 and data[1] == 0 and data[2:10] == b"GRF\x82\r\n\x1a\n":
        cont_ver = 2

    if cont_ver == 2:
        offset = struct.unpack_from("<I", data, 10)[0]
        data_len = min(flen, 14 + offset)
        md5 = hashlib.md5(data[:data_len]).hexdigest().upper()
        pos = 14
        compression = data[pos]
        pos += 1
        s0_num = struct.unpack_from("<I", data, pos)[0]
        pos += 5 + s0_num  # skip sprite 0
        grfid, grf_name = None, None
        while pos + 5 <= flen:
            num = struct.unpack_from("<I", data, pos)[0]
            pos += 4
            if num == 0:
                break
            stype = data[pos]
            pos += 1
            if stype == 0xFF:
                act = data[pos]
                if act == 0x08:
                    grfid = data[pos + 2 : pos + 6].hex().upper()
                    name_bytes = data[pos + 6 : pos + num].split(b"\x00")[0]
                    try:
                        grf_name = name_bytes.decode("utf-8", errors="replace")
                    except Exception:
                        grf_name = str(name_bytes)
                    break
                pos += num
            else:
                pos += num
        return cont_ver, grfid, md5, grf_name
    else:
        md5 = hashlib.md5(data).hexdigest().upper()
        pos = 0
        s0_num = struct.unpack_from("<H", data, pos)[0]
        pos += 3 + s0_num
        grfid, grf_name = None, None
        while pos + 3 <= flen:
            num = struct.unpack_from("<H", data, pos)[0]
            pos += 2
            if num == 0:
                break
            stype = data[pos]
            pos += 1
            if stype == 0xFF:
                act = data[pos]
                if act == 0x08:
                    grfid = data[pos + 2 : pos + 6].hex().upper()
                    name_bytes = data[pos + 6 : pos + num].split(b"\x00")[0]
                    grf_name = name_bytes.decode("utf-8", errors="replace")
                    break
                pos += num
            else:
                pos += num
        return cont_ver, grfid, md5, grf_name


def fetch_from_bananas(unique_ids, dest_dir):
    """Download NewGRFs from BaNaNaS CDN using TCP handshake + HTTP CDN balancer."""
    os.makedirs(dest_dir, exist_ok=True)
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(6.0)
    s.connect(("content.openttd.org", 3978))

    payload = struct.pack("<B", len(unique_ids))
    for u in unique_ids:
        payload += struct.pack("<BI", 2, u)
    s.sendall(struct.pack("<HB", 3 + len(payload), 2) + payload)

    cids, names = [], {}
    try:
        while True:
            hdr = s.recv(3)
            if not hdr or len(hdr) < 3:
                break
            plen, ptype = struct.unpack("<HB", hdr)
            body = b""
            rem = plen - 3
            while rem > 0:
                c = s.recv(min(rem, 4096))
                if not c:
                    break
                body += c
                rem -= len(c)
            if ptype == 4:
                _, cid, _ = struct.unpack_from("<BII", body, 0)
                off = 9
                idx = body.find(b"\x00", off)
                name = body[off:idx].decode("utf-8", errors="replace")
                cids.append(cid)
                names[cid] = name
    except Exception:
        pass
    s.close()

    if not cids:
        return []

    req_body = "\n".join(str(c) for c in cids) + "\n"
    req = urllib.request.Request(
        "https://binaries.openttd.org/bananas",
        data=req_body.encode(),
        headers={"User-Agent": "OpenTTD/16.0"},
    )
    with urllib.request.urlopen(req) as resp:
        for line in resp.read().decode().strip().split("\n"):
            if not line:
                continue
            parts = line.split(",")
            cid = int(parts[0])
            url = parts[-1]
            print(f"Downloading {names.get(cid, 'Package')} from {url}...")
            with urllib.request.urlopen(
                urllib.request.Request(url, headers={"User-Agent": "OpenTTD/16.0"}), timeout=120
            ) as dl:
                data = dl.read()
                with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as tar:
                    for member in tar.getmembers():
                        if member.name.lower().endswith(".grf"):
                            fname = os.path.basename(member.name)
                            extracted = tar.extractfile(member).read()
                            with open(os.path.join(dest_dir, fname), "wb") as out_f:
                                out_f.write(extracted)
                            print(f"  -> Extracted {fname} ({len(extracted)} bytes)")
