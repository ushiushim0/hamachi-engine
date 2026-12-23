# What android/quick.sh needs besides the shell.
#   quick.py hooks <this tree> <older tree>   gives an engine from before them the scene tool and its hooks
#   quick.py table <output>                   per scene the cycles at one clock, and how far to trust them; exit status 1: other results
import math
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


def fit(runs, k):
    """The same work is more cycles at a higher clock (memory takes as long as ever): 6 % between 3.8 and 4.4 GHz. So
    log(cycles) = scene and engine + b * log(clock), one b for all, and everything compared at a scene's mean clock.
    {scene: {engine: (cycles, relative error)}}"""
    points = [(s, w, math.log(r[k]), math.log(r[k] / r[k + 1])) for s in runs for w in runs[s] for r in runs[s][w]]
    mean = {}
    for s, w, c, f in points:
        mean.setdefault((s, w), []).append((c, f))
    mean = {q: (sum(c for c, _ in v) / len(v), sum(f for _, f in v) / len(v), len(v)) for q, v in mean.items()}
    xx = sum((f - mean[s, w][1]) ** 2 for s, w, c, f in points)
    b = sum((f - mean[s, w][1]) * (c - mean[s, w][0]) for s, w, c, f in points) / xx if xx > 1e-6 else 0
    b = min(max(b, 0), 1)
    left = len(points) - len(mean) - 1
    var = sum((c - mean[s, w][0] - b * (f - mean[s, w][1])) ** 2 for s, w, c, f in points) / left if left > 0 else 0
    out = {}
    for (s, w), (c, f, n) in mean.items():
        clocks = [x[3] for x in points if x[0] == s]
        off = f - sum(clocks) / len(clocks)
        out.setdefault(s, {})[w] = (math.exp(c - b * off), math.sqrt(var / n + (var * off * off / xx if xx > 1e-6 else 0)))
    return out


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
        if 'same' not in g[9]:
            wrong.add('%s (%s engine)' % (scene, which))
        if min(float(g[i]) for i in (3, 4, 6, 7)) > 0:
            runs.setdefault(scene, {}).setdefault(which, []).append([float(g[i]) for i in (3, 4, 6, 7)])
    for s in [s for s in runs if 'new' not in runs[s]]:  # said below
        del runs[s]
    if not runs:
        print('results: ' + (', '.join(sorted(wrong)) or 'no scene ran'))
        return 1
    both = all('old' in r for r in runs.values())
    names, columns = sorted(runs), []
    for k in (0, 2):
        c, column, sums, errors = fit(runs, k), [], [], []
        for s in names:
            new, e = c[s]['new']
            if both:
                old, eo = c[s]['old']
                sums.append(math.log(new / old))
                errors.append(math.hypot(e, eo))
                column.append('%7.0f -> %7.0f %+5.1f%% +-%.1f' % (old, new, (new / old - 1) * 100, errors[-1] * 100))
            else:
                column.append('%7.0f +-%.1f%%' % (new, e * 100))
        if both and len(names) > 1:
            column.append('%18s %+5.1f%% +-%.1f' % ('', (math.exp(sum(sums) / len(sums)) - 1) * 100, math.hypot(*errors) / len(sums) * 100))
        columns.append(column)
    print('%-14s %-34s   %-34s' % ('Mcycles', ' first run (translating)', ' again (translated)'))
    for i, a in enumerate(columns[0]):
        print('%-14s %-34s   %-34s' % (names[i] if i < len(names) else 'mean', a, columns[1][i]))
    print('results: ' + ('DIFFERENT in ' + ', '.join(sorted(wrong)) if wrong else 'all the same'))
    return 1 if wrong else 0


if sys.argv[1] == 'hooks':
    hooks(*sys.argv[2:4])
else:
    sys.exit(table(sys.argv[2]))
