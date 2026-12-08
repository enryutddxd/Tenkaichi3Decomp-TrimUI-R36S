#!/usr/bin/env python3
"""Puts an APK together and signs it, with no Android SDK (no zipalign, no apksigner, no Java).

    apktool.py pack <base.apk> <out.apk> [path/in/apk=file ...]    base.apk (aapt2 link's: the manifest, resources)
                                                                     plus the files given, aligned and signed
    apktool.py keygen                                                a key and certificate in port/android/signing/

- Alignment (what zipalign does): every stored entry's data starts at a multiple of 4; native libraries (.so) are
  stored, not compressed, at a multiple of 16384 (extractNativeLibs=false: Android maps them straight from the APK,
  and devices with 16 KB pages need that). The padding goes in the local header's extra field (id 0xD935).
- Signing: APK Signature Scheme v2 (Android 7 and later; minSdk 26): the 1 MB chunks' SHA-256 digests of the entries,
  the central directory and its end record, signed with RSA PKCS#1 v1.5 / SHA-256 (algorithm 0x0103), in an
  "APK Sig Block 42" (id 0x7109871A) put before the central directory.
Needs the Python package `cryptography`. (Rewritten 2026-12: the first version was lost with its workspace.)
"""
import hashlib, os, pathlib, struct, sys, zipfile, zlib

HERE = pathlib.Path(__file__).resolve().parent
SIGN = HERE.parent / "signing"
KEY = SIGN / "debug.key.pem"
CERT = SIGN / "debug.cert.pem"


def keygen():
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.x509.oid import NameOID
    import datetime
    SIGN.mkdir(exist_ok=True)
    k = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "Tenkaichi3Decomp Android")])
    now = datetime.datetime(2026, 1, 1)
    c = (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(k.public_key())
         .serial_number(x509.random_serial_number()).not_valid_before(now)
         .not_valid_after(now + datetime.timedelta(days=365 * 30)).sign(k, hashes.SHA256()))
    KEY.write_bytes(k.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
    CERT.write_bytes(c.public_bytes(serialization.Encoding.PEM))
    (SIGN / ".gitignore").write_text("debug.key.pem\n")
    print(f"{KEY}\n{CERT}")


def write_zip(entries):
    """entries: [(name, data, compress)] -> the zip's bytes, stored entries aligned."""
    out = bytearray()
    cd = bytearray()
    for name, data, comp in entries:
        nb = name.encode()
        crc = zlib.crc32(data) & 0xFFFFFFFF
        if comp:
            co = zlib.compressobj(9, zlib.DEFLATED, -15)
            body = co.compress(data) + co.flush()
            method = 8
        else:
            body = data
            method = 0
        off = len(out)
        extra = b""
        if method == 0:
            align = 16384 if name.endswith(".so") else 4
            start = off + 30 + len(nb)
            pad = (-(start + 6)) % align  # (the extra field: id 0xD935, its size, the alignment, the padding)
            extra = struct.pack("<HHH", 0xD935, pad + 2, align) + b"\0" * pad
        out += struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0x0800, method, 0, 0x21, crc, len(body), len(data), len(nb), len(extra))
        out += nb + extra + body
        cd += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, 0x0800, method, 0, 0x21, crc, len(body), len(data), len(nb), 0, 0, 0, 0,
                          0, off)
        cd += nb
    cd_off = len(out)
    eocd = struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(entries), len(entries), len(cd), cd_off, 0)
    return bytes(out), bytes(cd), eocd


def chunk_digest(parts):
    digests = []
    for p in parts:
        for i in range(0, len(p), 1 << 20):
            c = p[i:i + (1 << 20)]
            digests.append(hashlib.sha256(b"\xa5" + struct.pack("<I", len(c)) + c).digest())
    return hashlib.sha256(b"\x5a" + struct.pack("<I", len(digests)) + b"".join(digests)).digest()


def lp(b):  # (a length-prefixed field: 4 bytes)
    return struct.pack("<I", len(b)) + b


def sign_v2(body, cd, eocd):
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import padding
    from cryptography import x509
    key = serialization.load_pem_private_key(KEY.read_bytes(), None)
    cert = x509.load_pem_x509_certificate(CERT.read_bytes()).public_bytes(serialization.Encoding.DER)
    pub = key.public_key().public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
    digest = chunk_digest([body, cd, eocd])  # (eocd's central directory offset: the one before the signing block)
    digests = lp(struct.pack("<I", 0x0103) + lp(digest))
    signed = lp(digests) + lp(lp(cert)) + lp(b"")
    sig = key.sign(signed, padding.PKCS1v15(), hashes.SHA256())
    signer = lp(signed) + lp(lp(struct.pack("<I", 0x0103) + lp(sig))) + lp(pub)
    value = lp(lp(signer))
    pair = struct.pack("<Q", 4 + len(value)) + struct.pack("<I", 0x7109871A) + value
    size = len(pair) + 8 + 16
    block = struct.pack("<Q", size) + pair + struct.pack("<Q", size) + b"APK Sig Block 42"
    eocd2 = eocd[:16] + struct.pack("<I", len(body) + len(block)) + eocd[20:]
    return body + block + cd + eocd2


def pack(base, out, extra):
    entries = []
    with zipfile.ZipFile(base) as z:
        for i in z.infolist():
            if i.filename.startswith("META-INF/"):
                continue
            data = z.read(i)
            entries.append((i.filename, data, i.filename not in ("resources.arsc",) and not i.filename.endswith(".png")))
    for e in extra:
        name, src = e.split("=", 1)
        data = pathlib.Path(src).read_bytes()
        entries.append((name, data, not name.endswith(".so")))
    if not KEY.exists():
        keygen()
    body, cd, eocd = write_zip(entries)
    pathlib.Path(out).write_bytes(sign_v2(body, cd, eocd))


if __name__ == "__main__":
    if len(sys.argv) >= 2 and sys.argv[1] == "keygen":
        keygen()
    elif len(sys.argv) >= 4 and sys.argv[1] == "pack":
        pack(sys.argv[2], sys.argv[3], sys.argv[4:])
    else:
        sys.exit(__doc__)
