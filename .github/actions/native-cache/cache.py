#!/usr/bin/env python3
"""Restore compatible CMake outputs without treating fresh checkouts as edits.

The cache is a private workflow artifact, so successive release tags can reuse
it. Only successful same-repository push/dispatch runs of this workflow qualify.
Snapshots are taken before signing or modifying build products for packaging.
"""
import argparse
from decimal import Decimal
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile

def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            result.update(chunk)
    return result.hexdigest()


def save(manifest, files):
    entries = {}
    for name, path in files:
        entries[name] = {"sha256": digest(path), "mtime_ns": path.stat().st_mtime_ns}
    data = {"schema": 1, "saved_ns": time.time_ns(), "files": entries}
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text(json.dumps(data, sort_keys=True), encoding="utf-8")
    print(f"Recorded {len(entries)} native build inputs")


def restore(manifest, files):
    if not manifest.exists():
        print("No previous native build inputs: cold build")
        return
    data = json.loads(manifest.read_text(encoding="utf-8"))
    if data.get("schema") != 1:
        raise ValueError("Unsupported native cache input manifest")
    files = list(files)
    # An added header can change __has_include or shadow another include before
    # a dependency database knows about it. Invalidate compilation in that case,
    # rather than relying solely on previously recorded include dependencies.
    source_suffixes = {".h", ".hpp", ".hh", ".hxx", ".inc", ".inl", ".ipp", ".pch",
                       ".c", ".cc", ".cpp", ".cxx", ".m", ".mm"}
    previous_sources = {name for name in data["files"] if Path(name).suffix in source_suffixes}
    current_sources = {name for name, _ in files if Path(name).suffix in source_suffixes}
    layout_changed = previous_sources != current_sources
    if layout_changed:
        print("Source/header file set changed: invalidating compiled inputs")
    changed_time = max(time.time_ns(), data["saved_ns"] + 2_000_000_000)
    matched = changed = 0
    for name, path in files:
        entry = data["files"].get(name)
        if entry and entry["sha256"] == digest(path) and not (layout_changed and Path(name).suffix in source_suffixes):
            timestamp = entry["mtime_ns"]
            matched += 1
        else:
            timestamp = changed_time
            changed += 1
        os.utime(path, ns=(path.stat().st_atime_ns, timestamp))
    print(f"Native build inputs: {matched} unchanged; {changed} changed or new")


def pack(archive_path, common, paths):
    roots = [path.resolve() for path in paths]
    with tarfile.open(archive_path, "w:gz", compresslevel=1, format=tarfile.PAX_FORMAT, dereference=True) as archive:
        for root in paths:
            if not root.exists():
                continue
            candidates = [root, *root.rglob("*")] if root.is_dir() else [root]
            for path in candidates:
                if not (path.is_file() or path.is_dir() or path.is_symlink()):
                    continue
                name = path.relative_to(common).as_posix()
                if path.is_symlink():
                    destination = path.resolve()
                    if not any(destination == root or root in destination.parents for root in roots):
                        # Outputs sometimes alias an uncached product or SDK.
                        # Let the build recreate these external aliases itself.
                        print(f"Omitting external build alias: {name}")
                        continue
                    info = tarfile.TarInfo(name)
                    info.type = tarfile.SYMTYPE
                    info.linkname = os.readlink(path)
                    info.mode = path.lstat().st_mode & 0o777
                else:
                    info = archive.gettarinfo(str(path), arcname=name)
                # Xcode also records directory metadata and empty build paths.
                # Keep nanoseconds for both files and directories, and retain
                # product aliases instead of dereferencing or discarding them.
                timestamp = path.lstat().st_mtime_ns
                info.pax_headers["mtime"] = f"{timestamp // 10**9}.{timestamp % 10**9:09d}"
                if info.isfile():
                    with path.open("rb") as source:
                        archive.addfile(info, source)
                else:
                    archive.addfile(info)


def unpack(archive_path, common, paths):
    common = common.resolve()
    roots = [path.resolve() for path in paths]
    extracted = set()
    directories = []
    links = []

    def allowed(path):
        return any(path == root or root in path.parents for root in roots)

    def metadata(path, member, follow_symlinks=True):
        if follow_symlinks:
            os.chmod(path, member.mode & 0o777)
        timestamp = int(Decimal(member.pax_headers.get("mtime", str(member.mtime))) * 10**9)
        # Windows can create aliases but cannot set their own timestamps via
        # Python. Its MSBuild cache uses the target file metadata instead.
        if follow_symlinks or os.utime in os.supports_follow_symlinks:
            os.utime(path, ns=(timestamp, timestamp), follow_symlinks=follow_symlinks)

    with tarfile.open(archive_path, "r:gz") as archive:
        for member in archive:
            if Path(member.name).is_absolute() or ".." in Path(member.name).parts:
                raise ValueError(f"Unexpected path in native cache artifact: {member.name}")
            target = common / member.name
            if not allowed(target.resolve()) or (not allowed(target.parent.resolve()) and target not in roots):
                raise ValueError(f"Unexpected path in native cache artifact: {member.name}")
            if member.isdir():
                if target.is_symlink():
                    target.unlink()
                target.mkdir(parents=True, exist_ok=True)
                directories.append((target, member))
                continue
            if member.issym():
                # Defer symlinks so archive entries can never redirect later
                # file writes. Their destinations must also be cached outputs.
                destination = (target.parent / member.linkname).resolve()
                if not allowed(destination):
                    raise ValueError(f"Unexpected symbolic link in native cache artifact: {member.linkname}")
                links.append((target, member))
                continue
            if member.isfile():
                source = archive.extractfile(member)
            elif member.islnk():
                # Older artifacts may deduplicate Cargo's hard-linked libraries.
                # Copy only a file already validated and extracted from this
                # archive; never follow a link into pre-existing runner files.
                link_target = (common / member.linkname).resolve()
                if link_target not in extracted:
                    raise ValueError(f"Unexpected hard link in native cache artifact: {member.linkname}")
                source = link_target.open("rb")
            else:
                raise ValueError(f"Unexpected file type in native cache artifact: {member.name}")
            target.parent.mkdir(parents=True, exist_ok=True)
            if target.is_symlink():
                target.unlink()
            with source, target.open("wb") as destination:
                shutil.copyfileobj(source, destination)
            metadata(target, member)
            extracted.add(target)
    for target, member in links:
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.exists() or target.is_symlink():
            target.unlink()
        target.symlink_to(member.linkname)
        # Recheck chains after each link is created; none may escape the roots.
        if not allowed(target.resolve()):
            target.unlink()
            raise ValueError(f"Unexpected symbolic link in native cache artifact: {member.linkname}")
        metadata(target, member, follow_symlinks=False)
    # Child extraction changes parent mtimes, so restore directories last.
    for target, member in sorted(directories, key=lambda entry: len(entry[0].parts), reverse=True):
        metadata(target, member)


def tracked_inputs(repo):
    names = subprocess.check_output(
        ["git", "ls-files", "--cached", "--recurse-submodules", "-z"], cwd=repo
    ).decode("utf-8").split("\0")
    for name in sorted(set(names)):
        path = repo / name
        if name and path.is_file() and not path.is_symlink():
            yield name, path


def output_paths(repo, text):
    paths = []
    for line in text.splitlines():
        name = line.strip()
        if not name:
            continue
        path = repo / name
        # Cache only explicitly selected build outputs, never checked-out source.
        if not path.resolve().is_relative_to(repo / "build"):
            raise ValueError(f"Cache path must be inside build/: {name}")
        if path not in paths:
            paths.append(path)
    if not paths:
        raise ValueError("At least one build output path is required")
    manifest = repo / "build/native-cache-inputs.json"
    if not any(manifest == path or path in manifest.parents for path in paths):
        paths.append(manifest)
    return paths


def cache_name(repo, kind, paths):
    identity = [str(repo), kind, os.environ["ImageVersion"],
                os.environ["RUNNER_OS"], os.environ["RUNNER_ARCH"],
                sys.version, sys.executable,
                subprocess.check_output(["cmake", "--version"], text=True)]
    identity.extend(str(path.relative_to(repo)) for path in paths)
    # CMake flags, generators, packaging scripts and pinned submodule revisions
    # must agree. App source and version values are checked by the build itself.
    for name, path in tracked_inputs(repo):
        if (path.name in {"CMakeLists.txt", "CMakePresets.json"}
                or path.suffix == ".cmake"
                or (name.startswith((".github/", "scripts/"))
                    and path.suffix in {".py", ".yml", ".yaml", ".sh", ".ps1", ".json"})):
            identity.extend((name, digest(path)))
    identity.append("\n".join(
        line for line in subprocess.check_output(
            ["git", "ls-tree", "-r", "HEAD"], cwd=repo, text=True
        ).splitlines() if line.startswith("160000 ")))
    fingerprint = hashlib.sha256("\n".join(identity).encode()).hexdigest()[:24]
    return f"NativeBuildCache-v1-{os.environ['RUNNER_OS']}-{os.environ['RUNNER_ARCH']}-{fingerprint}"


def api(path):
    return json.loads(subprocess.check_output(["gh", "api", path], timeout=30))


def pull(name, repo, paths):
    repository = os.environ["GITHUB_REPOSITORY"]
    # GITHUB_WORKFLOW_REF ends in @refs/heads/... or @refs/tags/....
    workflow = os.environ["GITHUB_WORKFLOW_REF"].split("@", 1)[0].removeprefix(repository + "/")
    artifacts = api(f"repos/{repository}/actions/artifacts?name={name}&per_page=20")["artifacts"]
    for artifact in artifacts:
        if artifact["expired"]:
            continue
        run_id = artifact["workflow_run"]["id"]
        run = api(f"repos/{repository}/actions/runs/{run_id}")
        if (run["conclusion"] != "success" or run["path"] != workflow
                or run["head_repository"]["full_name"] != repository
                or run["event"] not in ("push", "workflow_dispatch")):
            continue
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with (root / "artifact.zip").open("wb") as output:
                subprocess.run(["gh", "api", f"repos/{repository}/actions/artifacts/{artifact['id']}/zip"],
                               stdout=output, check=True, timeout=120)
            with zipfile.ZipFile(root / "artifact.zip") as archive:
                with archive.open("native-build-cache.tar.gz") as source, (root / "cache.tar.gz").open("wb") as output:
                    shutil.copyfileobj(source, output)
            unpack(root / "cache.tar.gz", repo, paths)
        print(f"Restored compatible native cache from run {run_id}")
        return
    print("No compatible successful native cache: cold build")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("restore", "save"))
    args = parser.parse_args()
    repo = Path.cwd().resolve()
    paths = output_paths(repo, os.environ["NATIVE_CACHE_PATHS"])
    name = cache_name(repo, os.environ["NATIVE_CACHE_KIND"], paths)
    archive = Path(os.environ["RUNNER_TEMP"]) / "native-build-cache.tar.gz"
    manifest = repo / "build/native-cache-inputs.json"
    print(f"Native build cache: {name}")
    with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as output:
        output.write(f"name={name}\narchive={archive.as_posix()}\n")
    if args.mode == "restore":
        try:
            pull(name, repo, paths)
        except (subprocess.SubprocessError, json.JSONDecodeError, zipfile.BadZipFile) as error:
            print(f"::warning::Cache service unavailable; using a cold build: {error}")
        restore(manifest, tracked_inputs(repo))
    else:
        save(manifest, tracked_inputs(repo))
        pack(archive, repo, paths)
        print(f"Prepared native cache: {archive.stat().st_size / 1024**2:.1f} MiB")


if __name__ == "__main__":
    main()
