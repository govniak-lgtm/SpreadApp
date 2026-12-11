import base64
import hashlib
import hmac
import subprocess
import sys

inputs = [
    b"", b"abc", b"The quick brown fox jumps over the lazy dog",
    b"a" * 55, b"a" * 56, b"a" * 63, b"a" * 64,
    b"b" * 111, b"b" * 112, b"b" * 127, b"b" * 128,
    b"c" * 1000, "БТС-ЮСДТ тест подписи".encode(),
]

kv = [
    (b"key", b"The quick brown fox jumps over the lazy dog"),
    (b"", b""),
    (b"k" * 70, b"m" * 200),
    (b"secret", b"timestamp=1700000000000&symbol=BTCUSDT&side=BUY&type=MARKET&quantity=0.001"),
    ("секрет".encode(), "проверка".encode()),
]

expected = []
expected.append("SHA256")
expected += [hashlib.sha256(s).hexdigest() for s in inputs]
expected.append("SHA512")
expected += [hashlib.sha512(s).hexdigest() for s in inputs]
expected.append("HMACSHA256")
expected += [hmac.new(k, m, hashlib.sha256).hexdigest() for k, m in kv]
expected.append("HMACSHA512")
expected += [hmac.new(k, m, hashlib.sha512).hexdigest() for k, m in kv]
expected.append("HMACB64")
expected += [base64.b64encode(hmac.new(k, m, hashlib.sha256).digest()).decode() for k, m in kv]
expected.append("B64")
expected += [base64.b64encode(s).decode() for s in inputs]

out = subprocess.run([sys.argv[1]], capture_output=True, text=True, encoding="utf-8").stdout.splitlines()
out = [line.strip() for line in out]

bad = 0
if len(out) != len(expected):
    print(f"строк: получено {len(out)}, ожидалось {len(expected)}")
    bad += 1
for i, (a, b) in enumerate(zip(out, expected)):
    if a != b:
        bad += 1
        print(f"РАСХОЖДЕНИЕ #{i}\n  получено: {a}\n  ожидалось: {b}")
print("ИТОГ: " + ("всё совпало" if bad == 0 else f"ошибок {bad}"))
sys.exit(1 if bad else 0)
