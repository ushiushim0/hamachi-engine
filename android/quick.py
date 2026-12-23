# What android/quick.sh needs besides the shell.
#   quick.py hooks <this tree> <older tree>   gives an engine from before them the scene tool and its hooks
#   quick.py table <output>                   per scene the least cycles of all rounds; exit status 1: other results
import re
import sys


def read(path):
    return open(path, newline='', encoding='utf-8').read()


def write(path, text):
    open(path, 'w', newline='', encoding='utf-8').write(text)


def hooks(new, old):
    def change(name, mark, before, after):
        s = read(old + '/' + name)
        if mark in s:
            return
        if s.count(before) != 1:
            sys.exit('%s: no place for %s' % (name, mark))
        write(old + '/' + name, s.replace(before, after))

    a = '    void (*stop_hook)(HvCpu *cpu); /* debugging: call this there instead of leaving */\n'
    change('core/machine.h', 'exc_hook', a, a + '    void (*exc_hook)(HvCpu *cpu);\n')
    a = '    cpu->exit_reason = HV_EXIT_EXCEPTION;\n}\n'
    change('core/exception.c', 'exc_hook', a, a[:-2] + '    if (__builtin_expect(cpu->m->exc_hook != NULL, 0)) cpu->m->exc_hook(cpu);\n}\n')
    a = 'static uint64_t counter(void) {\n'
    change('core/sysreg.c', 'hv_counter_step', a, 'uint64_t hv_counter_step, hv_counter_value;\n' + a +
           '    if (hv_counter_step) return hv_counter_value += hv_counter_step;\n')
    a = "/* The guest's counter (CNTPCT)"
    change('core/sysreg.h', 'hv_counter_step', a, 'extern uint64_t hv_counter_step, hv_counter_value;\n' + a)
    a = '    if (type == 0) return 0;'
    change('core/translate.c', 'type == 0 || hv_counter_step', a, '    if (type == 0 || hv_counter_step) return 0;')
    a = '((insn >> 12) & 0xf) == 1) put_helper(e, pc, insn, HV_OP_WFI);'
    change('core/translate.c', '== 1 || hv_counter_step', a, a.replace('== 1)', '== 1 || hv_counter_step)'))
    write(old + '/tests/scene.c', read(new + '/tests/scene.c'))
    mk = read(old + '/android/Makefile')
    if '$(B)/scene:' not in mk:
        end = '$(B)/test_xhci: tests'
        s = read(new + '/android/Makefile')
        rule = s[s.index('# Pieces of a real macOS run'):s.index(end)]
        write(old + '/android/Makefile', mk.replace(end, rule + end, 1))


LINE = re.compile(r'(old|new) (\S+)\s+cold\s+([\d.]+) Mcycles\s+([\d.]+) ms\s+([\d.]+) Minsns \| '
                  r'warm\s+([\d.]+) Mcycles\s+([\d.]+) ms\s+([\d.]+) Minsns \| (.*)')


def table(path):
    runs, wrong = {}, set()
    for line in open(path, errors='replace'):
        g = re.match(r'(old|new) (\S+) DIED (\d+)', line)
        if g:
            wrong.add('%s (%s engine died, status %s)' % (g[2], g[1], g[3]))
            continue
        g = LINE.match(line)
        if not g:
            print(line.rstrip()[:220])
            continue
        which, scene = g[1], g[2]
        runs.setdefault(scene, {}).setdefault(which, []).append((float(g[3]), float(g[6]), float(g[8])))
        if 'same' not in g[9]:
            wrong.add('%s (%s engine)' % (scene, which))
    for s in [s for s in runs if 'new' not in runs[s]]:  # said below
        del runs[s]
    if not runs:
        print('results: ' + (', '.join(sorted(wrong)) or 'no scene ran'))
        return 1
    both = all('old' in r for r in runs.values())
    total = {}

    def change(a, b):
        return '%8.1f -> %8.1f %+6.1f%%' % (a, b, (b / a - 1) * 100) if a and b else '%8.1f -> %8.1f' % (a, b)

    def cell(values):  # per engine its figures of all rounds
        low = {w: min(v) for w, v in values.items()}
        for w in low:
            total[w] = total.get(w, 0) + low[w]
        if not both:
            v = values['new']
            return '%8.1f (spread %4.1f%%)' % (min(v), (max(v) / min(v) - 1) * 100 if min(v) else 0)
        return change(low['old'], low['new'])

    rows = []
    sums = []
    for k in (0, 1):
        total = {}
        rows.append([cell({w: [x[k] for x in v] for w, v in runs[s].items()}) for s in sorted(runs)])
        sums.append(change(total['old'], total['new']) if both else '%8.1f' % total['new'])
    print('%-14s %-28s   %-28s' % ('Mcycles', ' first run (translating)', ' again (translated)'))
    for i, s in enumerate(sorted(runs)):
        print('%-14s %-28s   %-28s' % (s, rows[0][i], rows[1][i]))
    if len(runs) > 1:
        print('%-14s %-28s   %-28s' % ('all', sums[0], sums[1]))
    print('results: ' + ('DIFFERENT in ' + ', '.join(sorted(wrong)) if wrong else 'all the same'))
    return 1 if wrong else 0


if sys.argv[1] == 'hooks':
    hooks(*sys.argv[2:4])
else:
    sys.exit(table(sys.argv[2]))
