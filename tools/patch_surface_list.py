import sys

p = 'kernel/surface.c'
s = open(p).read()
anchor = "void surface_drop(int tid) {"
impl = '''/* b151：88 号要的清单。一行一个「tid w h」，给桌面列一遍谁有画布。
 * 缓冲区由调用者给（内核侧临时数组，抄回用户态由 proc.c 负责）。 */
int surface_list(int caller, char *buf, int max) {
    (void)caller;
    int n = 0;
    for (int tid = 0; tid < SCHED_TASKS; tid++) {
        if (!g_surf[tid].used) {
            continue;
        }
        int w = 0, h = 0;
        if (!surface_size(tid, &w, &h) || w <= 0 || h <= 0) {
            continue;
        }
        char line[32];
        int k = 0;
        int vals[3];
        vals[0] = tid;
        vals[1] = w;
        vals[2] = h;
        for (int v = 0; v < 3; v++) {
            int x = vals[v];
            char t[8];
            int d = 0;
            if (x == 0) {
                t[d++] = '0';
            }
            while (x > 0) {
                t[d++] = (char)('0' + x % 10);
                x /= 10;
            }
            while (d > 0) {
                line[k++] = t[--d];
            }
            line[k++] = (v == 2) ? '\\n' : ' ';
        }
        if (n + k > max) {
            break;
        }
        for (int i = 0; i < k; i++) {
            buf[n++] = line[i];
        }
    }
    return n;
}

void surface_drop(int tid) {'''
if anchor not in s:
    sys.exit('surface anchor missing')
s = s.replace(anchor, impl, 1)
open(p, 'w').write(s)

k = 'kernel/k.h'
t = open(k).read()
old = "int surface_grab(int caller, uint64_t uva, int cap, int *info);"
new = ("int surface_grab(int caller, uint64_t uva, int cap, int *info);\n"
       "int surface_list(int caller, char *buf, int max);")
if old not in t:
    sys.exit('k.h anchor missing')
t = t.replace(old, new, 1)
open(k, 'w').write(t)
print('surface_list added')
