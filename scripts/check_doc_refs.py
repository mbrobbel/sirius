#!/usr/bin/env python3
# Copyright 2026, Sirius Contributors.
#
# Licensed under the Apache License, Version 2.0 (the "License").
# See the LICENSE file at the repo root for the full text.
"""Check that markdown docs only reference things that exist.

Inline code spans in the tracked first-party docs are checked for:

  path          a repo path (starting with a tracked top-level entry) that is
                not a tracked file or directory, or a bare source file name
                (`x.cpp`) that matches no tracked file name
  line-ref      a line-number reference (file.ext:NNN, file.ext:NNN-MMM,
                file.ext#LNNN, or "line NNN" prose next to a file name); line
                numbers go stale. URLs into other repositories are skipped.
  identifier    a first-party identifier (snake_case, a::b, ALL_CAPS_ENV) that
                appears nowhere in the tracked first-party sources
  unused-allow  an allowlist entry that no longer matches any hit

Fenced code blocks are not checked, but variables assigned in a doc's fenced
shell blocks count as defined in that doc. Paths also resolve relative to the
doc's directory. Paths and URLs built from placeholders (foo, bar, <owner>) and
gitignored paths are skipped. A bare operator name `x` matches the class
`sirius_physical_x`.

Submodule contents are never read, so results are the same with or without
submodules checked out. Exceptions go in scripts/check_doc_refs_allowlist.txt,
one `<token>  # reason` per line.

Output: one `path:line: kind: token` line per hit; exit status 1 if any.
Runs from anywhere inside the repo. No third-party deps.
"""

from __future__ import annotations

import argparse
import fnmatch
import pathlib
import re
import subprocess
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
ALLOWLIST = REPO_ROOT / "scripts" / "check_doc_refs_allowlist.txt"

# Docs in scope (fnmatch patterns over tracked paths; `*` crosses `/`).
DOC_PATTERNS = (
    "docs/*.md",
    "AGENTS.md",
    "CLAUDE.md",
    "*/CLAUDE.md",
    ".claude/skills/*.md",
    ".agents/skills/*.md",
    "src/*.md",
    "test/*.md",
    "tools/*.md",
    "scripts/*.md",
    "CONTRIBUTING.md",
    "rust/*.md",
    "sirius-duckdb/*.md",
    "utils/*.md",
    "conda.recipe/*.md",
    ".claude/commands/*.md",
    ".github/pull_request_template.md",
)
DOC_EXCLUDES = (
    "docs/site/*",
    # Example output whose references point at a hypothetical checkout.
    "*/pr-digest/references/example_digest.md",
)

# First-party sources whose words make up the identifier index.
SOURCE_DIRS = (
    "src/",
    "test/",
    "gateway/",
    "rust/",
    "python/",
    "scripts/",
    "tools/",
    "cmake/",
    "include/",
    "utils/",
    "sirius-duckdb/",
    ".github/",
)
SOURCE_ROOT_FILES = ("CMakeLists.txt", "Makefile", "CMakePresets.json")
SOURCE_ANYWHERE_SUFFIXES = (".py", ".yaml", ".yml", ".toml", ".cmake", ".sh")
SOURCE_EXCLUDE_PREFIXES = ("experimental/",)
# The checker and its allowlist would otherwise satisfy every allowlisted name.
SOURCE_EXCLUDE_FILES = (
    "scripts/check_doc_refs.py",
    "scripts/check_doc_refs_allowlist.txt",
)
SOURCE_SKIP_SUFFIXES = (
    ".md",
    ".parquet",
    ".duckdb",
    ".db",
    ".png",
    ".jpg",
    ".svg",
    ".gz",
    ".zst",
    ".avro",
    ".orc",
    ".bin",
    ".lock",
)
SOURCE_MAX_BYTES = 4 << 20

# Namespaces / prefixes of identifiers that are not first-party.
EXTERNAL_NAMESPACES = frozenset(
    {
        "std",
        "cudf",
        "rmm",
        "cuda",
        "thrust",
        "cub",
        "duckdb",
        "duckdb_parquet",
        "nvtx3",
        "cucascade",
        "arrow",
        "parquet",
        "boost",
        "fmt",
        "spdlog",
        "pybind11",
        "nixl",
        "kvikio",
        "Catch",
        "testing",
        "tokio",
        "serde",
        "substrait",
        "google",
        "absl",
        "nlohmann",
        "folly",
        "ucxx",
        "ucp",
        "cuco",
        "cuvs",
        "raft",
        "libcudf",
        "rapids",
        "aws",
        "Aws",
        "pyarrow",
        "pl",
        "pd",
        "np",
        "os",
        "sys",
    }
)
EXTERNAL_PREFIXES = (
    "cuda",
    "cudf",
    "cufile",
    "nvcomp",
    "nccl",
    "ucx",
    "__",
    # liburing, Linux and libc APIs.
    "io_uring_",
    "epoll_",
    "pthread_",
)
CATCH2_MACROS = frozenset(
    {
        "TEST_CASE",
        "SECTION",
        "REQUIRE",
        "REQUIRE_FALSE",
        "REQUIRE_THROWS",
        "REQUIRE_THROWS_AS",
        "REQUIRE_NOTHROW",
        "CHECK",
        "CHECK_FALSE",
        "CHECK_THROWS",
        "CHECK_THROWS_AS",
        "CHECK_NOTHROW",
        "SCENARIO",
        "GIVEN",
        "WHEN",
        "THEN",
        "TEMPLATE_TEST_CASE",
        "STATIC_REQUIRE",
        "SKIP",
        "INFO",
        "CAPTURE",
        "WARN",
        "FAIL",
        "SUCCEED",
    }
)
# Well-known environment variables owned by other tools.
EXTERNAL_ENV_PREFIXES = (
    "CUDA_",
    "NCCL_",
    "UCX_",
    "LD_",
    "CMAKE_",
    "PIXI_",
    "CONDA_",
    "GITHUB_",
    "RUST_",
    "CARGO_",
    "SCCACHE_",
    "AWS_",
    "NVIDIA_",
    "OMP_",
    "LIBCUDF_",
    "KVIKIO_",
    "CUFILE_",
    "RMM_",
    "PYTHON",
    "XDG_",
    # Linux, libc and libcurl constants.
    "SCHED_",
    "TCP_",
    "RTLD_",
    "RLIMIT_",
    "CAP_",
    "CURLOPT_",
    "CONFIG_",
    "FETCHCONTENT_",
)
SQL_WORDS = frozenset(
    """select from where group by order having limit offset insert update delete
    create drop alter table view index join inner left right outer full cross on
    using union intersect except distinct as with set pragma explain analyze
    describe show copy attach detach load install values into case when then
    else end and or not null is in between like cast""".split()
)

FENCE = re.compile(r"^\s*(```|~~~)\s*(\w*)")
SHELL_LANGS = frozenset({"bash", "sh", "shell", "zsh", "console"})
SHELL_ASSIGN = re.compile(
    r"(?:^|[\s;&|$])(?:export\s+|local\s+|readonly\s+)?([A-Za-z_]\w*)="
)
INLINE_CODE = re.compile(r"(`+)(.+?)\1")
LINK_TARGET = re.compile(r"\]\(([^)\s]+)\)")
SOURCE_EXTENSIONS = "cpp|hpp|cu|cuh|h|c|py|rs|cmake|toml|yaml|yml|sh|txt|json"
# path:NNN, path:NNN-MMM, path#LNNN (also inside URLs).
CODE_LINE_REF = re.compile(
    rf"[\w.\-/]*\w\.(?:{SOURCE_EXTENSIONS}|md)(?::\d+(?:-\d+)?(?::\d+)?\b|#L\d+)"
)
PINNED_BLOB = re.compile(r"/blob/[0-9a-f]{40}/")
PROSE_LINE = re.compile(r"\blines?\s+~?\d+", re.IGNORECASE)
FILE_NAME = re.compile(rf"[\w\-/]+\.(?:{SOURCE_EXTENSIONS})\b")
# A bare source file name with no directory.
BARE_SOURCE_FILE = re.compile(r"[\w\-]+\.(?:cpp|hpp|cu|cuh|h|py|rs|cmake|sh)")
OWN_REPO_URL = "github.com/sirius-db/sirius/"
PLACEHOLDER = re.compile(r"[*?\[{<$]|NNN|\.\.\.|XXX")
# Path segments that only appear in made-up examples.
PLACEHOLDER_SEGMENT = re.compile(r"(?:^|/)(?:foo|bar|baz|qux)(?:\.\w+)?(?:/|$|#|:)")
URL_TEMPLATE = re.compile(r"<[\w-]+>")
OPERATOR_CLASS_PREFIX = "sirius_physical_"
IDENT = re.compile(
    r"~?(?P<name>[A-Za-z_]\w*(?:::~?[A-Za-z_]\w*)*)"
    r"(?:<[^<>]*(?:<[^<>]*>[^<>]*)*>)?(?:\([^()]*\))?(?:<[^<>]*>)?"
)
SNAKE = re.compile(r"[a-z][a-z0-9]*(?:_[a-z0-9]+)+")
ENV = re.compile(r"[A-Z][A-Z0-9]*(?:_[A-Z0-9]+)+")
WORD = re.compile(r"[A-Za-z_]\w*")


class Repo:
    """Tracked-file view of the repo that never looks inside submodules."""

    def __init__(self, root: pathlib.Path) -> None:
        self.root = root
        out = subprocess.run(
            ["git", "ls-files", "-s", "-z"],
            cwd=root,
            check=True,
            capture_output=True,
        ).stdout.decode()
        self.files: set[str] = set()
        self.submodules: set[str] = set()
        self.symlinks: set[str] = set()
        for entry in out.split("\0"):
            if not entry:
                continue
            meta, path = entry.split("\t", 1)
            mode = meta.split(" ", 1)[0]
            if mode == "160000":
                self.submodules.add(path)
            else:
                if mode == "120000":
                    self.symlinks.add(path)
                self.files.add(path)
        self.dirs: set[str] = set()
        for path in self.files | self.submodules:
            parts = path.split("/")
            for i in range(1, len(parts)):
                self.dirs.add("/".join(parts[:i]))
        self.top_level = {p.split("/", 1)[0] for p in self.files | self.submodules}

    def ignored(self, paths: set[str]) -> set[str]:
        out = subprocess.run(
            ["git", "check-ignore", "--no-index", "--stdin", "-z"],
            cwd=self.root,
            input="\0".join(sorted(paths)).encode(),
            capture_output=True,
        ).stdout.decode()
        return {p for p in out.split("\0") if p}

    def in_submodule(self, path: str) -> bool:
        return any(path == s or path.startswith(s + "/") for s in self.submodules)

    def exists(self, path: str) -> bool:
        path = path.rstrip("/")
        if path in self.files or path in self.dirs:
            return True
        # Paths through a tracked symlink to a tracked directory.
        for link in self.symlinks:
            if path.startswith(link + "/"):
                target = (
                    pathlib.PurePosixPath(link).parent / self._readlink(link)
                ).as_posix()
                target = _normalize(target)
                return self.exists(target + path[len(link) :]) or self.in_submodule(
                    target
                )
        return False

    def _readlink(self, link: str) -> str:
        return (
            (self.root / link).readlink().as_posix()
            if (self.root / link).is_symlink()
            else ""
        )


def _normalize(path: str) -> str:
    parts: list[str] = []
    for part in path.split("/"):
        if part == "..":
            if parts:
                parts.pop()
        elif part not in ("", "."):
            parts.append(part)
    return "/".join(parts)


def docs_in_scope(repo: Repo) -> list[str]:
    return sorted(
        p
        for p in repo.files
        if p.endswith(".md")
        and p not in repo.symlinks
        and any(fnmatch.fnmatch(p, pat) for pat in DOC_PATTERNS)
        and not any(fnmatch.fnmatch(p, pat) for pat in DOC_EXCLUDES)
    )


def shell_variables(lines: list[str]) -> set[str]:
    """Names assigned in the fenced shell blocks of one doc."""
    names: set[str] = set()
    in_shell = in_fence = False
    for line in lines:
        m = FENCE.match(line)
        if m:
            in_fence = not in_fence
            in_shell = in_fence and m.group(2) in SHELL_LANGS
            continue
        if in_shell:
            names.update(SHELL_ASSIGN.findall(line))
    return names


def build_word_index(repo: Repo) -> set[str]:
    words: set[str] = set()
    for path in repo.files:
        if path in repo.symlinks or path.endswith(SOURCE_SKIP_SUFFIXES):
            continue
        if path.startswith(SOURCE_EXCLUDE_PREFIXES) or path in SOURCE_EXCLUDE_FILES:
            continue
        if not (
            path.startswith(SOURCE_DIRS)
            or path in SOURCE_ROOT_FILES
            or path.endswith(SOURCE_ANYWHERE_SUFFIXES)
        ):
            continue
        full = repo.root / path
        try:
            if full.stat().st_size > SOURCE_MAX_BYTES:
                continue
            data = full.read_bytes()
        except OSError:
            continue
        if b"\0" in data[:4096]:
            continue
        words.update(WORD.findall(data.decode("utf-8", "replace")))
    return words


def read_allowlist() -> dict[str, int]:
    """Allowlisted tokens and their line numbers."""
    entries: dict[str, int] = {}
    if not ALLOWLIST.exists():
        return entries
    for lineno, raw in enumerate(ALLOWLIST.read_text().splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if line:
            entries[line] = lineno
    return entries


class Checker:
    def __init__(self, repo: Repo, words: set[str], allow: dict[str, int]) -> None:
        self.repo = repo
        self.words = words
        self.allow = allow
        self.allow_used: set[str] = set()
        self.basenames = {p.rsplit("/", 1)[-1] for p in repo.files}
        self.hits: list[tuple[str, int, str, str]] = []
        self.missing_paths: list[tuple[str, int, str, str]] = []

    def hit(self, doc: str, lineno: int, kind: str, token: str) -> None:
        if token in self.allow:
            self.allow_used.add(token)
        else:
            self.hits.append((doc, lineno, kind, token))

    def check_doc(self, doc: str) -> None:
        text = (self.repo.root / doc).read_text(encoding="utf-8", errors="replace")
        lines = text.splitlines()
        self.doc_dir = pathlib.PurePosixPath(doc).parent.as_posix()
        self.shell_vars = shell_variables(lines)
        in_fence = False
        for lineno, line in enumerate(lines, 1):
            if FENCE.match(line):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            spans = [m.group(2).strip() for m in INLINE_CODE.finditer(line)]
            prose = INLINE_CODE.sub(" ", line)
            for span in spans:
                self.check_span(doc, lineno, span)
            for target in LINK_TARGET.findall(prose):
                self.check_url(doc, lineno, target)
            self.check_prose_line_ref(doc, lineno, line)

    def check_span(self, doc: str, lineno: int, span: str) -> None:
        for word in span.split():
            word = word.strip("'\"(),;")
            if "://" in word:
                self.check_url(doc, lineno, word)
                continue
            if PLACEHOLDER_SEGMENT.search(word):
                continue
            for m in CODE_LINE_REF.finditer(word):
                self.hit(doc, lineno, "line-ref", m.group(0))
            if word.startswith("./"):
                word = word[2:]
            if self.looks_like_path(word):
                self.check_path(doc, lineno, word)
            elif BARE_SOURCE_FILE.fullmatch(word) and word not in self.basenames:
                self.missing_paths.append((doc, lineno, word, word))
        # Check the leading name of `KEY=value`, `fn(a, b)` and `T<a, b>`.
        name = span.split("=", 1)[0].strip() if "=" in span else span
        if " " in name:
            m = re.match(r"~?[A-Za-z_][\w:]*(?=[(<])", name)
            name = m.group(0) if m else name
        if " " not in name:
            self.check_identifier(doc, lineno, name)

    def check_url(self, doc: str, lineno: int, url: str) -> None:
        # Permalinks pinned to a commit do not drift; skip them.
        if PINNED_BLOB.search(url) or URL_TEMPLATE.search(url):
            return
        if "://" in url:
            # Line numbers in other repositories are not ours to keep current.
            if OWN_REPO_URL not in url:
                return
            url = url.split("://", 1)[1]
            url = url[url.find("/") :] if "/" in url else ""
        for m in CODE_LINE_REF.finditer(url):
            self.hit(doc, lineno, "line-ref", m.group(0))

    def check_prose_line_ref(self, doc: str, lineno: int, line: str) -> None:
        for m in PROSE_LINE.finditer(line):
            window = line[max(0, m.start() - 80) : m.end() + 80]
            if FILE_NAME.search(window):
                self.hit(doc, lineno, "line-ref", m.group(0))
                return

    def looks_like_path(self, word: str) -> bool:
        head = word.split("/", 1)[0]
        if head not in self.repo.top_level:
            return False
        return "/" in word or "." in head

    def check_path(self, doc: str, lineno: int, word: str) -> None:
        # Drop a trailing :symbol / ::symbol (line numbers are reported as line-ref).
        path = word.split(":", 1)[0].split("#", 1)[0].rstrip(".,")
        if not path or self.repo.in_submodule(path.rstrip("/")):
            return
        placeholder = PLACEHOLDER.search(path)
        if placeholder:
            # Only the literal directory prefix must exist.
            prefix = path[: placeholder.start()]
            prefix = prefix[: prefix.rfind("/")] if "/" in prefix else ""
            if not prefix or self.repo.in_submodule(prefix) or self.repo.exists(prefix):
                return
            path = prefix + "/"
        if self.repo.exists(path):
            return
        if self.doc_dir != "." and self.repo.exists(
            _normalize(f"{self.doc_dir}/{path}")
        ):
            return
        self.missing_paths.append((doc, lineno, word, path))

    def finish(self) -> None:
        """Report missing paths, except gitignored ones (build and run outputs)."""
        if self.missing_paths:
            # Directory-only patterns (`dir/`) match only with the slash.
            ignored = self.repo.ignored(
                {
                    q
                    for _, _, _, p in self.missing_paths
                    for q in (p, p.rstrip("/") + "/")
                }
            )
            for doc, lineno, word, path in self.missing_paths:
                if path not in ignored and path.rstrip("/") + "/" not in ignored:
                    self.hit(doc, lineno, "path", word)
        allowlist = ALLOWLIST.relative_to(REPO_ROOT).as_posix()
        for token, lineno in self.allow.items():
            if token not in self.allow_used:
                self.hits.append((allowlist, lineno, "unused-allow", token))
        self.hits.sort()

    def check_identifier(self, doc: str, lineno: int, span: str) -> None:
        m = IDENT.fullmatch(span)
        if not m:
            return
        name = m.group("name")
        parts = [p.lstrip("~") for p in name.split("::")]
        if len(parts) > 1:
            if parts[0] in EXTERNAL_NAMESPACES or parts[0].startswith(
                EXTERNAL_PREFIXES
            ):
                return
            to_check = parts
        else:
            word = parts[0]
            if word.lower() in SQL_WORDS or word in CATCH2_MACROS:
                return
            if word in self.shell_vars:
                return
            if OPERATOR_CLASS_PREFIX + word in self.words:
                return
            if word.startswith(EXTERNAL_PREFIXES):
                return
            if SNAKE.fullmatch(word):
                to_check = [word]
            elif ENV.fullmatch(word):
                if word.startswith(EXTERNAL_ENV_PREFIXES):
                    return
                to_check = [word]
            else:
                return
        if any(p and p not in self.words for p in to_check):
            self.hit(doc, lineno, "identifier", span)


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.parse_args()
    repo = Repo(REPO_ROOT)
    checker = Checker(repo, build_word_index(repo), read_allowlist())
    for doc in docs_in_scope(repo):
        checker.check_doc(doc)
    checker.finish()
    for doc, lineno, kind, token in checker.hits:
        print(f"{doc}:{lineno}: {kind}: {token}")
    if checker.hits:
        print(
            f"{len(checker.hits)} problem(s). Fix the doc, or add a reasoned entry "
            "to scripts/check_doc_refs_allowlist.txt (remove unused entries).",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
