"""Checks what a pull request adds, before anybody reads it. Ends with 1 when something must not go in.

    python3 check-change.py <base commit> [<head commit>]

It reads the change through git and never runs a line of it. A secret is never printed: only its place and kind.
"""
import re
import subprocess
import sys

MAX_BYTES = 1_000_000
SECRET = {
    "a private key": rb"-----BEGIN [A-Z ]*PRIVATE KEY-----",
    "a private JWK": rb'"d"\s*:\s*"[A-Za-z0-9_-]{40,}"',
    "a signed token": rb"\beyJ[\w-]{10,}\.eyJ[\w-]{10,}\.[\w-]{20,}",
    "a GitHub token": rb"\bgh[pousr]_[A-Za-z0-9]{30,}|github_pat_\w{40,}",
    "a Discord webhook": rb"discord(?:app)?\.com/api/webhooks/\d+/[\w-]+",
    "a cloud key": rb"\bAKIA[0-9A-Z]{16}\b|\bAIza[\w-]{35}|\bsk-[A-Za-z0-9_-]{30,}",
}
USER_FOLDER = rb"(?i)[A-Z]:(?:\\\\?|/)+Users(?:\\\\?|/)+(?!me\b|jane?\b|player\b|public\b|build\b|user\b|you\b|name\b|<|%|\$|\.\.\.)[A-Za-z0-9_.-]{2,}"
GAME = {"rpf", "zmt", "ztd", "zdr", "zft", "zdd", "ztyp", "zmap", "ytd", "ydr", "yft", "ydd", "ymap", "ytyp", "gfx", "awc", "rbf", "pso", "sxd"}
PROGRAM = {"exe", "dll", "so", "lib", "a", "sys", "msi", "bat", "scr", "zip", "7z", "rar", "gz", "xz", "jar", "pyc", "pdb"}
MAGIC = {b"RSC8": "a game file", b"RSC7": "a game file", b"RPF": "a game file", b"8FPR": "a game file", b"9FPR": "a game file", b"MZ": "a program",
         b"\x7fELF": "a program", b"PK\x03\x04": "an archive", b"SQLite format 3": "a database"}
HASHES = re.compile(rb"\b0x(?:[0-9A-Fa-f]{16}|[0-9A-Fa-f]{8})(?=u|U|\b)")
HASHES_MAX = 150


def git(*args):
    return subprocess.run(["git", *args], check=True, capture_output=True).stdout


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    head = sys.argv[2] if len(sys.argv) == 3 else "HEAD"
    base = git("merge-base", sys.argv[1], head).decode().strip()
    found = []
    names = [n for n in git("diff", "--name-only", "--no-renames", "--diff-filter=AM", "-z", base, head).split(b"\0") if n]
    for raw in names:
        name = raw.decode("utf-8", "replace")
        shown = name.encode("unicode_escape").decode()
        kind = git("ls-tree", head, "--", ":(literal)" + name).split(b" ", 1)[0]
        if kind != b"100644" and kind != b"100755":
            found.append((shown, "is a link or a submodule, not a file"))
            continue
        data = git("show", head + ":" + name)
        end = name.rsplit(".", 1)[-1].lower()
        if end in GAME:
            found.append((shown, "looks like a file of the game"))
        if end in PROGRAM:
            found.append((shown, "is a program, script file or archive: say how to build it instead"))
        if len(data) > MAX_BYTES:
            found.append((shown, "is larger than 1 MB"))
        for start, what in MAGIC.items():
            if data.startswith(start):
                found.append((shown, "starts like " + what))
        added = b"\n".join(l[1:] for l in git("diff", "--no-renames", "--unified=0", "--text", base, head, "--", ":(literal)" + name).splitlines()
                           if l.startswith(b"+") and not l.startswith(b"+++"))
        for what, pattern in SECRET.items():
            if re.search(pattern, added):
                found.append((shown, "adds " + what))
        if re.search(USER_FOLDER, added):
            found.append((shown, "adds a path with somebody's Windows user name"))
        if len(set(HASHES.findall(added))) > HASHES_MAX:
            found.append((shown, "adds a long list of numbers that looks copied out of the game"))
    for commit in git("rev-list", "--no-merges", base + ".." + head).decode().split():
        if not re.search(rb"(?m)^Signed-off-by: .+ <.+@.+>\s*$", git("show", "-s", "--format=%B", commit)):
            found.append(("commit " + commit[:8], "is not signed off: git commit --amend -s, or git rebase --signoff for several"))
    for where, what in found:
        print(where + " " + what)
    print("%d files looked at, %d to fix. The rules are in CONTRIBUTING.md." % (len(names), len(found)))
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
