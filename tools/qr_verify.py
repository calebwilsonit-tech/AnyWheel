"""Independent QR decoder used to check AnyWheel's QR encoder (byte mode, versions 1-9).
Reads a module matrix ("0101...|0110..." rows), validates format BCH bits, unmasks,
extracts codewords, verifies Reed-Solomon syndromes and decodes the text."""
import sys

FMT_MASK = 0x5412
ECC_PER_BLOCK = {'L': [0,7,10,15,20,26,18,20,24,30], 'M': [0,10,16,26,18,24,16,18,22,22]}
NUM_BLOCKS = {'L': [0,1,1,1,1,1,2,2,2,2], 'M': [0,1,1,1,2,2,4,4,4,5]}

# GF(256) tables, primitive polynomial 0x11D
EXP = [0]*512; LOG = [0]*256; v = 1
for i in range(255):
    EXP[i] = v; LOG[v] = i; v <<= 1
    if v & 0x100: v ^= 0x11D
for i in range(255, 512): EXP[i] = EXP[i-255]

def syndromes_ok(block):
    # codeword polynomial evaluated at alpha^0..alpha^(n_ecc-1) must be 0
    return all(poly_eval(block, EXP[i]) == 0 for i in range(n_ecc_global))

def poly_eval(cw, x):
    y = 0
    for c in cw:
        y = (EXP[LOG[y]+LOG[x]] if y and x else 0) ^ c
    return y

def bch_format_valid(bits15):
    v = bits15 ^ FMT_MASK
    rem = v
    for i in range(14, 9, -1):
        if rem & (1 << i): rem ^= 0x537 << (i-10)
    return rem == 0, v >> 10

def main(text):
    m = [[c == '1' for c in r] for r in text.strip().split('|')]
    size = len(m); ver = (size-17)//4
    get = lambda x, y: m[y][x]
    # format bits copy 1 (around top-left finder), bit i per spec placement
    pos1 = [(8,0),(8,1),(8,2),(8,3),(8,4),(8,5),(8,7),(8,8),(7,8),(5,8),(4,8),(3,8),(2,8),(1,8),(0,8)]
    pos2 = [(size-1-i,8) for i in range(8)] + [(8,size-7+i) for i in range(7)]
    f1 = sum(get(x,y) << i for i,(x,y) in enumerate(pos1))
    f2 = sum(get(x,y) << i for i,(x,y) in enumerate(pos2))
    ok1, d1 = bch_format_valid(f1); ok2, d2 = bch_format_valid(f2)
    assert ok1 and ok2 and d1 == d2, f"format bits invalid ({ok1},{ok2},{d1},{d2})"
    ecl = {0:'M',1:'L',2:'H',3:'Q'}[d1 >> 3]; mask = d1 & 7
    assert not get(8, size-8) is False, "dark module missing"
    # function-pattern map
    fn = [[False]*size for _ in range(size)]
    def mark(x,y):
        if 0<=x<size and 0<=y<size: fn[y][x]=True
    for cx,cy in [(3,3),(size-4,3),(3,size-4)]:
        for dy in range(-4,5):
            for dx in range(-4,5): mark(cx+dx,cy+dy)
    for i in range(size): mark(6,i); mark(i,6)
    if ver >= 2:
        n = ver//7+2; step = (ver*4+n*2+1)//(n*2-2)*2
        ps = [6] + sorted([size-7-k*step for k in range(n-1)])
        for i,a in enumerate(ps):
            for j,b in enumerate(ps):
                if (i==0 and j==0) or (i==0 and j==len(ps)-1) or (i==len(ps)-1 and j==0): continue
                for dy in range(-2,3):
                    for dx in range(-2,3): mark(a+dx,b+dy)
    for x,y in pos1+pos2+[(8,size-8)]: mark(x,y)
    masks = [lambda x,y:(x+y)%2==0, lambda x,y:y%2==0, lambda x,y:x%3==0, lambda x,y:(x+y)%3==0,
             lambda x,y:(x//3+y//2)%2==0, lambda x,y:x*y%2+x*y%3==0, lambda x,y:(x*y%2+x*y%3)%2==0,
             lambda x,y:((x+y)%2+x*y%3)%2==0]
    bits = []
    right = size-1
    while right >= 1:
        if right == 6: right = 5
        for vert in range(size):
            for j in range(2):
                x = right-j; up = ((right+1)&2)==0; y = size-1-vert if up else vert
                if not fn[y][x]: bits.append(get(x,y) ^ masks[mask](x,y))
        right -= 2
    cws = [sum(bits[i*8+k] << (7-k) for k in range(8)) for i in range(len(bits)//8)]
    raw = (16*ver+128)*ver+64
    if ver >= 2:
        n = ver//7+2; raw -= (25*n-10)*n-55
    nraw = raw//8; nb = NUM_BLOCKS[ecl][ver]; ec = ECC_PER_BLOCK[ecl][ver]
    global n_ecc_global; n_ecc_global = ec
    nshort = nb - nraw % nb; shortlen = nraw // nb
    lens = [shortlen if i < nshort else shortlen+1 for i in range(nb)]
    blocks = [[] for _ in range(nb)]; k = 0
    for i in range(max(lens)):
        for j in range(nb):
            if i < lens[j] - ec or (i >= max(lens)-ec):
                pass
    # de-interleave: data part then ecc part
    k = 0
    datalens = [l-ec for l in lens]
    for i in range(max(datalens)):
        for j in range(nb):
            if i < datalens[j]: blocks[j].append(cws[k]); k += 1
    for i in range(ec):
        for j in range(nb): blocks[j].append(cws[k]); k += 1
    for b in blocks: assert syndromes_ok(b), "Reed-Solomon check failed"
    data = [c for j in range(nb) for c in blocks[j][:datalens[j]]]
    dbits = ''.join(f'{c:08b}' for c in data)
    assert dbits[:4] == '0100', "not byte mode"
    cc = 8 if ver <= 9 else 16
    n = int(dbits[4:4+cc], 2)
    out = bytes(int(dbits[4+cc+8*i:12+cc+8*i], 2) for i in range(n)).decode()
    print(f"OK  version={ver} ecl={ecl} mask={mask} blocks={nb} text={out}")

if __name__ == '__main__':
    main(open(sys.argv[1]).read())
