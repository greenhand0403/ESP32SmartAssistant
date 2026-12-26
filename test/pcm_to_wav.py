import re
import wave
from pathlib import Path

lines = Path("rec-log.txt").read_text(encoding="utf-8", errors="replace").splitlines()
rate = expected = None
parts = []
done = False
for line in lines:
    m = re.search(r"PCM_BEGIN rate=(\d+) bytes=(\d+)", line)
    if m:
        rate, expected = map(int, m.groups())
        parts, done = [], False
    elif rate is not None and line.startswith("PCM:"):
        chunk = line[4:].strip()
        if not re.fullmatch(r"[0-9a-fA-F]+", chunk) or len(chunk) % 2:
            raise ValueError("bad hex line")
        parts.append(bytes.fromhex(chunk))
    elif rate is not None and line.strip() == "PCM_END":
        done = True
        break

pcm = b"".join(parts)
assert done and len(pcm) == expected and len(pcm) % 2 == 0, "incomplete PCM"
Path("rec.pcm").write_bytes(pcm)
with wave.open("rec.wav", "wb") as f:
    f.setnchannels(1)
    f.setsampwidth(2)
    f.setframerate(rate)
    f.writeframes(pcm)
print(f"{len(pcm)} B, {len(pcm)/2/rate:.3f} s, {rate} Hz")