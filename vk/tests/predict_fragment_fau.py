# SPDX-License-Identifier: MIT
"""Derive expected traces from #601 before running the ICD. No test output is read."""
import hashlib
from pathlib import Path
import re

# Draws whose fragment constant tables are identical to the preceding table.
# Keys are kick ordinals, values are zero-based draw ordinals within the kick.
changes = {k: [1] for k in [5,6,7,32,37,42,47,52,57,62,67,72,77,82,87,92,97,98,111,114,117,120,133,136,139,142,155,158,161,164,204]}
changes.update({177: [2, 3, 6, 7], 179: [2, 4], 185: [1, 2, 3], 188: [1, 2, 3]})
baselines = {11: '0a716da9b32018ba1557ae48b3162682adc67e460b6ba23631c18fe54ec25bbe',
             13: 'c4607274b1b910ce68c4a6028a857dc87fc902cf2c27f24700abad495a8b0a8e'}


def predict(src, arch):
    kicks = src.split('kick dev0 #')
    assert len(kicks) == 206
    released = {}
    for i, idx in changes.items():
        fields = re.findall(r'FAU_f r\d+ = BO0\+0x(\w+)\^0x(\w+)', kicks[i])
        for j in idx:
            old, count = (int(s, 16) for s in fields[j])
            prev = int(fields[j - 1][0], 16)
            assert old > prev and old not in released and fields[j][1] == fields[j-1][1]
            released[old] = (prev, 64 if count <= 0x800 else 128)
        runs = list(re.finditer(r'(?m)^ *(\d+) RUN_IDVS', kicks[i]))
        assert len(runs) == len(fields)
        saves = [int(runs[j][1]) for j in idx]

        def renumber(m):
            n = int(m[1])
            return '%5d ' % (n - sum(x <= n for x in saves))

        k = re.sub(r'(?m)^ *(\d+) (?=[A-Z])', renumber, kicks[i])
        kicks[i] = re.sub(r'\d+(?= instructions\))', lambda m: str(int(m[0]) - len(idx)), k)
    assert len(released) == 43

    def relocate(m):
        va = int(m[1], 16)
        while va in released:
            va = released[va][0]
        delta = sum(size for addr, (_, size) in released.items() if addr < va)
        return 'BO0+0x%x' % (va - delta)

    return re.sub(r'BO0\+0x([0-9a-f]+)', relocate, 'kick dev0 #'.join(kicks))


for arch, digest in baselines.items():
    path = Path('vk/tests/golden/vk_draw-v%d.txt' % arch)
    assert hashlib.sha256(path.read_bytes()).hexdigest() == digest
    result = predict(path.read_text(), arch)
    print(arch, hashlib.sha256(result.encode()).hexdigest())
    path.write_text(result)
