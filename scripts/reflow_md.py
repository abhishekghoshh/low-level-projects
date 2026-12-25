#!/usr/bin/env python3
"""Reflow Markdown prose to unwrapped paragraphs (one line per paragraph/list item).

Preserves verbatim: fenced code blocks (``` / ~~~), indented code (>=4 spaces),
headings, thematic breaks, tables, HTML blocks/comments, link reference
definitions, blockquote inner structure (reflowed inside the quote marker),
hard breaks (trailing backslash or 2+ spaces) force a line break.
List continuations are joined onto their item line.
Usage: reflow_md.py [--check] file...
"""
import re, sys

FENCE = re.compile(r'^\s*(```|~~~)')
HEADING = re.compile(r'^\s{0,3}#{1,6}\s')
HR = re.compile(r'^\s*(-{3,}|\*{3,}|_{3,})\s*$')
TABLE = re.compile(r'^\s*\|')
HTML = re.compile(r'^\s{0,3}<')
LINKDEF = re.compile(r'^\s{0,3}\[[^\]]+\]:\s')
LIST = re.compile(r'^(\s*)([-*+]|\d{1,9}[.)])\s+')
QUOTE = re.compile(r'^(\s{0,3}>\s?)')
TASK = re.compile(r'^\s*[-*+]\s+\[[ xX]\]\s+')


def is_blank(s): return s.strip() == ''
def is_hardbreak(s): return s.rstrip().endswith('\\') or re.search(r'  +$', s) is not None


def reflow_lines(lines):
    out, para = [], []

    def flush():
        if para:
            out.append(' '.join(p.strip() for p in para))
            para.clear()

    i, n = 0, len(lines)
    fence = None
    while i < n:
        line = lines[i]
        # fenced code
        m = FENCE.match(line)
        if m:
            flush()
            if fence is None:
                fence = m.group(1)
                out.append(line)
            else:
                out.append(line)
                if line.lstrip().startswith(fence):
                    fence = None
            i += 1
            continue
        if fence is not None:
            out.append(line); i += 1; continue
        if is_blank(line):
            flush(); out.append(''); i += 1; continue
        if HEADING.match(line) or HR.match(line) or TABLE.match(line) or HTML.match(line) or LINKDEF.match(line):
            flush(); out.append(line); i += 1; continue
        # blockquote: reflow the inner text recursively-ish (simple join)
        qm = QUOTE.match(line)
        if qm:
            flush()
            prefix = qm.group(1)
            inner = []
            qlines = []
            while i < n:
                q = QUOTE.match(lines[i])
                if q:
                    qlines.append(lines[i][len(q.group(1)):])
                    i += 1
                elif is_blank(lines[i]):
                    # blank may end quote or be lazy continuation; peek
                    j = i + 1
                    if j < n and QUOTE.match(lines[j]):
                        qlines.append(''); i += 1
                    else:
                        break
                else:
                    break
            # reflow inner paragraphs, keep list/heading lines as-is
            block = []
            buf = []
            for ql in qlines:
                if is_blank(ql) or HEADING.match(ql) or LIST.match(ql):
                    if buf: block.append(' '.join(x.strip() for x in buf)); buf = []
                    block.append(ql)
                else:
                    buf.append(ql)
            if buf: block.append(' '.join(x.strip() for x in buf))
            if not block: block = ['']
            for b in block:
                out.append((prefix + b) if b.strip() else prefix.rstrip())
            continue
        # indented code block (4+ spaces, not a list continuation)
        lm = LIST.match(line)
        if line.startswith('    ') and not lm and (i == 0 or is_blank(lines[i-1] if para == [] else '')):
            flush(); out.append(line); i += 1; continue
        if lm:
            flush()
            item = [line]
            indent = len(lm.group(1))
            i += 1
            # consume continuation lines: indented more than marker, or
            # lazy (non-blank, not a new block start) until blank/new list
            while i < n:
                nl = lines[i]
                if is_blank(nl):
                    # lookahead: continuation only if next nonblank is indented
                    j = i + 1
                    if j < n and lines[j].startswith(' ' * (indent + 2)) and not LIST.match(lines[j]):
                        flush_item = ' '.join(x.strip() for x in item)
                        out.append(flush_item)
                        out.append(nl)
                        item = []
                        i += 1
                        continue
                    break
                if LIST.match(nl) and len(nl) - len(nl.lstrip()) <= indent:
                    break
                if HEADING.match(nl) or TABLE.match(nl) or FENCE.match(nl) or HR.match(nl):
                    break
                # continuation: must be indented >= indent+2 OR lazy paragraph text
                if len(nl) - len(nl.lstrip()) >= indent + 2 or not para and item:
                    item.append(nl); i += 1; continue
                break
            if item:
                out.append(' '.join(x.strip() for x in item))
            continue
        # plain paragraph text (incl. lazy list continuations handled above)
        para.append(line)
        i += 1
    flush()
    return out


def main():
    check = '--check' in sys.argv
    files = [a for a in sys.argv[1:] if a != '--check']
    changed = 0
    for path in files:
        with open(path, encoding='utf-8') as f:
            src = f.read()
        lines = src.split('\n')
        new = reflow_lines(lines)
        # normalize: collapse 3+ blank lines to 1, ensure single trailing newline
        res, blanks = [], 0
        for l in new:
            if is_blank(l):
                blanks += 1
                if blanks > 1: continue
            else:
                blanks = 0
            res.append(l)
        text = '\n'.join(res).rstrip('\n') + '\n'
        if text != src:
            changed += 1
            print(f'REFLOW {path}')
            if check:
                print(f'  (would change, {len(src.splitlines())} -> {len(text.splitlines())} lines)')
            else:
                with open(path, 'w', encoding='utf-8') as f:
                    f.write(text)
    print(f'{changed} file(s) need reflow' if check else f'reflowed {changed} file(s)')
    return 1 if (check and changed) else 0


if __name__ == '__main__':
    sys.exit(main())
