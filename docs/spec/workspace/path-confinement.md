## Spec: Workspace Path Confinement

### Purpose
Ensure all file operations (read, write, edit) stay within the workspace root
directory. Uses lexical path normalisation with slash-terminated prefix
matching to prevent `../` traversal and sibling-directory prefix collisions;
for existing paths and existing ancestors it also canonicalizes the real path
and refuses symlink components resolving outside the root (and dangling
symlink leaves on writes).

### Ownership
- **Source files**: `lib/workspace.cpp`, `include/agent/workspace.h`
- **Test files**: `tests/run_tests.cpp` — `workspace_confines_relative_and_rejects_escape`, `read_write_tools_reject_paths_outside_workspace`, `workspace_rejects_symlink_escape`

---

### Contract

| Dimension | Detail |
|-----------|--------|
| **Input** | User-supplied path (relative or absolute) |
| **Output** | Resolved absolute, normalised path within workspace, or error |
| **Error states** | Empty path → rejected. `../` traversal → rejected. Absolute path outside root → rejected. |
| **Invariants** | See below. |
| **Thread safety** | Function-local static root — `reset_root()` is NOT thread-safe. `confine()` reads root which is set once at startup. |

### Invariants

1. Root resolution order: run-scoped workspace root > cached/`$AMBER_WORKSPACE`/`cwd` process root.
2. Root is always absolute and normalised.
3. Lexical normalisation runs first; existing paths canonicalize and reject a
   real target outside the root, non-existent paths check the deepest existing
   ancestor, and dangling symlink leaves are refused. Symlink checks are
   check-time, not open-time (see Known gaps).
4. Trailing `/` on root prevents `"/tmp/amber_ws2"` being considered inside `"/tmp/amber_ws"`.
5. `confine()` is called BEFORE any file I/O — no file is opened before the confinement check.
6. Empty paths are always rejected.

---

### Scenarios

#### [PC-01] Relative path resolved to workspace

- **Given**: Workspace root = `/project`
- **Input**: `confine("src/main.cpp", resolved, err)`
- **Expected**: `ok=true`. `resolved = "/project/src/main.cpp"`.
- **Regression guard**: `workspace_confines_relative_and_rejects_escape` test.

#### [PC-02] Normalised relative path

- **Given**: Workspace root = `/project`
- **Input**: `confine("./x/../y.txt", resolved, err)`
- **Expected**: `ok=true`. `resolved = "/project/y.txt"`.
- **On failure**: Double `..` not collapsed.

#### [PC-03] Traversal escape rejected

- **Given**: Workspace root = `/tmp/amber_ws`
- **Input**: `confine("../../etc/passwd", resolved, err)`
- **Expected**: `ok=false`. `error = "path escapes workspace root (/tmp/amber_ws): ../../etc/passwd"`.
- **Regression guard**: `workspace_confines_relative_and_rejects_escape` test.

#### [PC-04] Absolute path outside workspace

- **Given**: Workspace root = `/tmp/amber_ws`
- **Input**: `confine("/etc/passwd", resolved, err)`
- **Expected**: `ok=false`.
- **Regression guard**: `read_write_tools_reject_paths_outside_workspace` test.

#### [PC-05] Sibling prefix collision rejected

- **Given**: Workspace root = `/tmp/amber_ws`
- **Input**: `confine("/tmp/amber_ws2/x", resolved, err)`
- **Expected**: `ok=false` — trailing `/` on root prevents `amber_ws2` from matching `amber_ws`.
- **Regression guard**: `workspace_confines_relative_and_rejects_escape` test.

#### [PC-06] Empty path

- **Given**: Any root
- **Input**: `confine("", resolved, err)`
- **Expected**: `ok=false`, `error = "empty path"`.

#### [PC-07] Same path as root

- **Given**: Workspace root = `/project`
- **Input**: `confine("/project", resolved, err)`
- **Expected**: `ok=true`. `resolved = "/project"` (exact match, not prefix).

#### [PC-08] Symlink escape rejected

- **Given**: Workspace root = `/tmp/amber_ws_symlink`; `escape -> /tmp/amber_outside_symlink`
- **Input**: `confine("escape/secret.txt", resolved, err)`
- **Expected**: `ok=false`; read/write tools refuse to read or create through the link.
- **Regression guard**: `workspace_rejects_symlink_escape` (a symlink resolving inside the root remains usable).

---

### API: Workspace::relative()

```cpp
static std::string relative(const std::string& path);
```

Strips the workspace root prefix from an absolute path, returning a workspace-
relative path. Used by tools (read, search) to display compact file paths in
output summaries rather than full absolute paths.

- If `path` does not start with the workspace root, returns `path` unchanged.
- Returns `"."` when `path` equals the root exactly.
- Never throws.

### Cross-references

- **Depends on**: `workspace/security-model.md`
- **Depended on by**: `tools/read-tool.md`, `tools/write-tool.md`, `tools/search-tool.md`
- **Threat model**: [security/threat-model.md](../security/threat-model.md) — TB-9 covers path boundaries, races and non-isolation.
- **Test coverage**: `tests/run_tests.cpp`: `workspace_confines_relative_and_rejects_escape`, `read_write_tools_reject_paths_outside_workspace`, `workspace_rejects_symlink_escape`

### Known gaps

1. **Check-then-open TOCTOU** — Symlinks are resolved at `confine()` time; a symlink swapped before the tool opens the path is a residual race (read/write use standard streams, not openat/O_NOFOLLOW; write is not atomic). Tracked in [threat-model.md](../security/threat-model.md) G4.
2. **Not every reader is confined** — Project skill scans, project instructions, plugins and subprocesses use ordinary file I/O or OS rights; confinement applies to supported file tools and a few callers (TUI file commands, MCP `cwd`, job `cwd`).
3. **`AMBER_WORKSPACE` is read once** — Changing the env var after first root resolution has no effect (cached per process; run-scoped roots override it).
