"""Build .github/workflows/manual-ci.yml (fork only) from upstream ci.yml and host-tools.yml.
Usage: python3 gen_manual_ci.py ci.yml host-tools.yml > manual-ci.yml"""
import re, sys
ci = open(sys.argv[1]).read()
host = open(sys.argv[2]).read()

def add_ref(text):
    out = []
    lines = text.split("\n")
    i = 0
    while i < len(lines):
        ln = lines[i]
        out.append(ln)
        m = re.match(r"^(\s*)- uses: actions/checkout@", ln)
        if m:
            ind = m.group(1) + "  "
            if i + 1 < len(lines) and lines[i + 1] == ind + "with:":
                out.append(lines[i + 1])
                out.append(ind + "  ref: ${{ inputs.ref }}")
                i += 2
                continue
            out.append(ind + "with:")
            out.append(ind + "  ref: ${{ inputs.ref }}")
        i += 1
    return "\n".join(out)

head = """# FORK ONLY (aurelmarius/harmony-ng): never part of an upstream pull request.
# The automatic workflows are disabled on this fork; this one runs only when started by hand:
#   gh workflow run manual-ci.yml -R aurelmarius/harmony-ng -f ref=<branch or sha> [-f kernels=true]
# Generated from ci.yml and host-tools.yml of upstream main by gen_manual_ci.py; regenerate after a sync.
name: Manual CI
run-name: Manual CI on ${{ inputs.ref }}

on:
  workflow_dispatch:
    inputs:
      ref:
        description: Branch, tag or commit to test
        required: true
        type: string
      kernels:
        description: Also build the Linux 6.18 kernels
        required: false
        type: boolean
        default: false

"""
ci_jobs = ci[ci.index("\njobs:\n") + 1:]
kernel_step = re.compile(r"(      - name: Kernel sources changed\?\n        id: kernel\n        run: \|\n)(?:          .*\n|\s*\n)*?(?=\n  \S|\Z)", re.M)
if not kernel_step.search(ci_jobs):
    sys.exit("kernel step not found")
ci_jobs = kernel_step.sub(lambda m: m.group(1) +
    "          if [ \"${{ inputs.kernels }}\" = \"true\" ]; then echo \"kernel=true\" >> \"$GITHUB_OUTPUT\"; else echo \"kernel=false\" >> \"$GITHUB_OUTPUT\"; fi\n",
    ci_jobs, count=1)
host_jobs = host[host.index("\njobs:\n") + len("\njobs:\n"):]
body = ci_jobs.rstrip("\n") + "\n\n" + host_jobs
sys.stdout.write(head + add_ref(body))
