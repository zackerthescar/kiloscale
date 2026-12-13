#!/usr/bin/env bash
# Piglit run inside the guest. Env (pass via CMDLINE_EXTRA? no: edit defaults or use /repo/guest/linux/tests/piglit.env):
#   PIGLIT_TESTS   regex(es) space separated, each passed as -t (default: quick sanity list)
#   PIGLIT_PROFILE profile (default quick)   PIGLIT_PLATFORM gbm|glx|x11_egl|surfaceless_egl|wayland (default: auto)
#   PIGLIT_TEST_TIMEOUT per-test seconds (default 60)  PIGLIT_JOBS (default 1)  PIGLIT_TIMEOUT total seconds (default 1500)
# Host side: PIGLIT_TESTS="..." guest/linux/run.sh with TEST=... ; run.sh forwards PIGLIT_* via kilo.env=
R=${R:-/results}
cd "$R" || exit 1
export XDG_RUNTIME_DIR=/tmp/xdg; mkdir -p $XDG_RUNTIME_DIR; chmod 700 $XDG_RUNTIME_DIR
for kv in $(tr ' ' '\n' </proc/cmdline | sed -n 's/^kilo.env.//p'); do export "$(echo "${kv%%=*}")=$(echo "${kv#*=}" | tr '%' ' ')"; done
[ -f /repo/guest/linux/tests/piglit.env ] && . /repo/guest/linux/tests/piglit.env
# NB: names are e.g. spec@ext_framebuffer_object@fbo-clear (patterns are unanchored regexes)
# piglit test names use "@" as separator; "/" in patterns is converted for convenience
TESTS=${PIGLIT_TESTS:-"shaders@glsl-(vs|fs)-(abs|add|bitwise|clamp|cos|dot|exp|floor|if|mul|mix|uniform|varying) spec@glsl-1.50@execution@geometry@(basic|primitive) fbo-(clear|blit|3d) texturing@texture-(rg|swizzle)"}
TESTS=${TESTS//\//@}
PROFILE=${PIGLIT_PROFILE:-quick}
if lspci -nn | grep -q '1002:'; then
    modprobe radeon; sleep 3
    dmesg | grep -iE 'radeon|r600|\[drm' >dmesg-gpu.txt
    GPU=r600
else GPU=llvmpipe; export WLR_RENDERER_ALLOW_SOFTWARE=1; fi
echo "gpu=$GPU" >piglit-env.txt; eglinfo -B 2>&1 | grep -E 'renderer|version' >>piglit-env.txt; true 2>&1
PLAT=${PIGLIT_PLATFORM:-}
targs=(); for t in $TESTS; do targs+=(-t "$t"); done
# Run under cage (wayland) with xwayland so glx/x11_egl platforms work on both GPUs
cat >run-piglit.sh <<EOF
exec piglit run ${PLAT:+-p $PLAT} -o -j ${PIGLIT_JOBS:-1} -1 --timeout ${PIGLIT_TEST_TIMEOUT:-60} ${targs[@]@Q} $PROFILE $R/piglit-results
EOF
if [ -z "$PLAT" ]; then
    WLR_RENDERER_ALLOW_SOFTWARE=1 timeout "${PIGLIT_TIMEOUT:-1500}" cage -- bash run-piglit.sh >piglit-log.txt 2>&1
else
    timeout "${PIGLIT_TIMEOUT:-1500}" bash run-piglit.sh >piglit-log.txt 2>&1
fi
echo "piglit rc=$?" >>piglit-log.txt
python3 - <<'PY' >"$R/piglit-summary.txt"
import json, os, collections, bz2
p = os.environ.get("R", "/results") + "/piglit-results"
tests = {}
f = os.path.join(p, "results.json.bz2")
if os.path.exists(f):
    tests = json.load(bz2.open(f)).get("tests", {})
elif os.path.exists(os.path.join(p, "results.json")):
    tests = json.load(open(os.path.join(p, "results.json"))).get("tests", {})
else:  # incomplete run: metadata/tests/*.json
    d = os.path.join(p, "tests")
    for n in sorted(os.listdir(d)) if os.path.isdir(d) else []:
        try:
            for k, v in json.load(open(os.path.join(d, n))).items(): tests[k] = v
        except Exception: pass
fl = open(os.environ.get("R=", "") or (os.environ.get("R","/results")+"/piglit-failures.txt"), "w")
c = collections.Counter(t.get("result", "?") for t in tests.values())
for k, t in sorted(tests.items()):
    if t.get("result") not in ("pass", "skip", "notrun"):
        fl.write("=== %s [%s] time=%s\ncmd: %s\n%s\n%s\n\n" % (k, t.get("result"), t.get("time", {}).get("end", 0) - t.get("time", {}).get("start", 0) if isinstance(t.get("time"), dict) else "", t.get("command", ""), (t.get("out") or "")[-1500:], (t.get("err") or "")[-1500:]))
fl.close()
print("total", len(tests), dict(c))
for st in ("fail", "crash", "timeout", "warn", "incomplete"):
    for k, t in sorted(tests.items()):
        if t.get("result") == st: print(st.upper(), k)
PY
head -3 piglit-summary.txt
echo done >"$R/DONE"
