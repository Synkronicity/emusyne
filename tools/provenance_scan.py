# provenance_scan.py OURS_DIR THEIRS_LIST OUT: find code in OURS that may be copied from THEIRS.
# (X360_PROVENANCE_AUDIT.md in the notes: how it was used, with a positive control first.)
# THEIRS_LIST: lines "name path" (a project name and a folder). Reads C/C++ sources only; runs nothing.
# Five checks:
#  1 exact lines (comments and spacing stripped, at least 40 characters, not boilerplate)
#  2 token runs with identifiers kept: k=20 tokens, winnowed (MOSS-style), merged into regions
#  3 token runs with identifiers blanked (renamed copies): k=40 tokens
#  4 distinctive numeric constants (>= 5 hex digits or long decimals/floats) shared, per function-ish window
#  5 comment phrases: 8-word shingles shared
import os, re, sys, hashlib, collections

EXT = ('.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.inl', '.inc')
TOK = re.compile(r'0[xX][0-9a-fA-F]+[uUlL]*|\d+\.\d*(?:[eE][-+]?\d+)?[fF]?|\d+(?:[eE][-+]?\d+)?[uUlLfF]*|[A-Za-z_]\w*|<<=|>>=|->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||::|[-+*/%&|^~!<>=?:;,.(){}\[\]]')
KEYWORDS = set('''auto bool break case char const constexpr continue default do double else enum extern float for goto if inline int
long return short signed sizeof static struct switch typedef union unsigned void volatile while class namespace template typename
using public private protected virtual operator new delete this true false nullptr static_cast reinterpret_cast const_cast
u8 u16 u32 u64 i8 i16 i32 i64 uint8_t uint16_t uint32_t uint64_t int8_t int16_t int32_t int64_t size_t'''.split())

def read(path):
    try:
        return open(path, encoding='utf-8', errors='replace').read()
    except OSError:
        return ''

def split_comments(text):
    """(code with comments blanked, list of (line, comment text))"""
    out = []; comments = []; i = 0; n = len(text); line = 1
    while i < n:
        c = text[i]
        if text.startswith('//', i):
            j = text.find('\n', i); j = n if j < 0 else j
            comments.append((line, text[i + 2:j])); out.append(' ' * (j - i)); i = j
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2); j = n if j < 0 else j + 2
            seg = text[i:j]; comments.append((line, seg[2:-2])); out.append(re.sub(r'[^\n]', ' ', seg)); line += seg.count('\n'); i = j
        elif c == '"' or c == "'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == '\\' else 1
            j = min(j + 1, n); seg = text[i:j]; out.append(seg); line += seg.count('\n'); i = j
        else:
            if c == '\n': line += 1
            out.append(c); i += 1
    return ''.join(out), comments

def tokens(code):
    res = []
    for ln, l in enumerate(code.split('\n'), 1):
        if l.lstrip().startswith('#'):
            continue
        for m in TOK.finditer(l):
            res.append((m.group(0), ln))
    return res

def files_under(root):
    for d, _, fs in os.walk(root):
        if '/.git' in d: continue
        for f in fs:
            if f.endswith(EXT): yield os.path.join(d, f)

def kgrams(toks, k, blank):
    vals = [('ID' if (blank and re.match(r'[A-Za-z_]', t) and t not in KEYWORDS) else t) for t, _ in toks]
    hs = []
    for i in range(len(vals) - k + 1):
        h = int.from_bytes(hashlib.blake2b(' '.join(vals[i:i + k]).encode(), digest_size=8).digest(), 'little')
        hs.append((h, i))
    return hs

def winnow(hs, w):
    fp = {}
    for i in range(0, max(1, len(hs) - w + 1)):
        win = hs[i:i + w]
        if not win: break
        h, p = min(win, key=lambda x: (x[0], -x[1]))
        fp[p] = h
    return fp  # position -> hash

def norm_line(l):
    return re.sub(r'\s+', '', l)

BOILER = re.compile(r'^(#include|#pragma|#define|namespace|using|template|public:|private:|protected:|return;|break;|default:|\}|\{)')

def main():
    ours_dir, theirs_list, out_path = sys.argv[1:4]
    theirs = [l.split(None, 1) for l in open(theirs_list).read().splitlines() if l.strip()]
    report = open(out_path, 'w')
    # Ours
    ours = {}
    for p in files_under(ours_dir):
        code, comments = split_comments(read(p))
        ours[p] = (code, comments, tokens(code))
    # Theirs: indexes
    line_index = collections.defaultdict(set)      # normalized line -> {(proj, file, line)}
    fp_kept = collections.defaultdict(set)          # hash -> {(proj, file, tokline)}
    fp_blank = collections.defaultdict(set)
    const_index = collections.defaultdict(set)      # constant -> {(proj, file)}
    shingle_index = collections.defaultdict(set)
    nfiles = 0
    for proj, root in theirs:
        for p in files_under(root):
            nfiles += 1
            code, comments = split_comments(read(p))
            rel = os.path.relpath(p, root)
            for ln, l in enumerate(code.split('\n'), 1):
                s = l.strip()
                if len(norm_line(s)) >= 40 and not BOILER.match(s):
                    line_index[norm_line(s)].add((proj, rel, ln))
            toks = tokens(code)
            for h, i in kgrams(toks, 20, False):
                fp_kept[h].add((proj, rel, toks[i][1]))
            for h, i in kgrams(toks, 40, True):
                fp_blank[h].add((proj, rel, toks[i][1]))
            for t, ln in toks:
                if is_distinct_const(t): const_index[canon_const(t)].add((proj, rel))
            for ln, c in comments:
                for sh in shingles(c): shingle_index[sh].add((proj, rel, ln))
    report.write(f'theirs: {nfiles} files from {", ".join(p for p, _ in theirs)}\n')
    report.write(f'ours: {len(ours)} files under {ours_dir}\n\n')
    # 1 exact lines
    report.write('== 1. exact lines (>= 40 chars, comments and spacing stripped) ==\n')
    n1 = 0
    for p, (code, comments, toks) in sorted(ours.items()):
        for ln, l in enumerate(code.split('\n'), 1):
            s = l.strip()
            k = norm_line(s)
            if len(k) >= 40 and not BOILER.match(s) and k in line_index:
                hits = sorted(line_index[k])[:3]
                n1 += 1
                report.write(f'{os.path.relpath(p, ours_dir)}:{ln}: {s[:140]}\n    = {"; ".join(f"{a}:{b}:{c}" for a, b, c in hits)}\n')
    report.write(f'-- {n1} lines\n\n')
    # 2 and 3 token runs
    for label, idx, k, blank in (('2. token runs, identifiers kept (k=20)', fp_kept, 20, False), ('3. token runs, identifiers blanked (k=40)', fp_blank, 40, True)):
        report.write(f'== {label} ==\n')
        total = 0
        for p, (code, comments, toks) in sorted(ours.items()):
            hs = kgrams(toks, k, blank)
            # every k-gram position that matches, grouped into runs of consecutive positions
            matched = [(i, idx[h]) for h, i in hs if h in idx]
            runs = []
            for i, where in matched:
                if runs and i - runs[-1][1] <= 3:
                    runs[-1][1] = i; runs[-1][2].update(w[:2] for w in where)
                else:
                    runs.append([i, i, set(w[:2] for w in where)])
            for a, b, where in runs:
                span = b - a + k
                if span < (k + 10):
                    continue
                total += 1
                l0, l1 = toks[a][1], toks[min(b + k - 1, len(toks) - 1)][1]
                srcs = collections.Counter(w for w in where)
                report.write(f'{os.path.relpath(p, ours_dir)}:{l0}-{l1}: {span} tokens; like {", ".join(f"{x}:{y}" for x, y in list(srcs)[:3])}\n')
        report.write(f'-- {total} regions\n\n')
    # 4 constants
    report.write('== 4. distinctive constants shared (per file of ours: constants also in a file of theirs; files sharing >= 3) ==\n')
    for p, (code, comments, toks) in sorted(ours.items()):
        consts = set(canon_const(t) for t, _ in toks if is_distinct_const(t))
        per_file = collections.defaultdict(set)
        for c in consts:
            for w in const_index.get(c, ()):
                per_file[w].add(c)
        best = sorted(per_file.items(), key=lambda x: -len(x[1]))[:4]
        best = [(w, cs) for w, cs in best if len(cs) >= 3]
        if best:
            report.write(f'{os.path.relpath(p, ours_dir)} ({len(consts)} distinctive constants):\n')
            for (proj, rel), cs in best:
                report.write(f'    {proj}:{rel}: {len(cs)} shared: {" ".join(sorted(cs)[:12])}\n')
    report.write('\n')
    # 5 comments
    report.write('== 5. comment phrases shared (8 words) ==\n')
    n5 = 0
    for p, (code, comments, toks) in sorted(ours.items()):
        for ln, c in comments:
            for sh in shingles(c):
                if sh in shingle_index:
                    n5 += 1
                    w = sorted(shingle_index[sh])[0]
                    report.write(f'{os.path.relpath(p, ours_dir)}:{ln}: "{sh}" = {w[0]}:{w[1]}:{w[2]}\n')
                    break
    report.write(f'-- {n5} comments\n')

def is_distinct_const(t):
    if re.match(r'0[xX][0-9a-fA-F]+', t):
        digits = re.sub(r'[uUlL]+$', '', t)[2:].lstrip('0')
        return len(digits) >= 5 and len(set(digits)) >= 3
    if re.match(r'\d+\.\d+', t):
        return len(re.sub(r'[^0-9]', '', t).rstrip('0')) >= 5
    if re.match(r'\d+$', t):
        return len(t) >= 7 and len(set(t)) >= 3
    return False

def canon_const(t):
    if re.match(r'0[xX]', t):
        return '0x' + re.sub(r'[uUlL]+$', '', t)[2:].lower().lstrip('0')
    return t.rstrip('fFuUlL')

def shingles(c):
    words = re.findall(r'[A-Za-z][A-Za-z0-9\'-]*', c.lower())
    return set(' '.join(words[i:i + 8]) for i in range(len(words) - 7))

if __name__ == '__main__':
    main()
