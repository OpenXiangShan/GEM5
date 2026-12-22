# Publish NEMU REF

Use **Actions → Publish NEMU REF → Run workflow** on `xs-dev`. Run it once
for a new release, before submitting a PR that needs the new files or before
rerunning its checks. Upstream commits and weekly benchmarks never move the
pins automatically.

1. Push the reviewed recipe to a branch in this repository. Set a new
   `release` in `util/nemu_ref/lock.json` when changing build inputs.
2. Enter the full **GEM5 commit SHA** in `recipe_sha`. Leave `reuse_sha256`
   empty for a new release. Approvers must inspect the exact commit,
   including build and resolver code, NEMU pins and dependency changes.
3. Wait for both jobs. Save the **Bundle SHA256** and recipe SHA in the
   upgrade PR. Rerun any consumer checks that started too early.

The node job fetches the pinned Git objects, runs the recipe's build.py,
and stages all variants and the recipe on its local release share. The open
job downloads that same bundle from the run. Each job checks the digest,
probes the register ABI on a private copy and runs the recipe's resolver
before publishing a new directory with a same-filesystem rename. Existing
releases must match byte for byte. The seven-day artifact transports the
files. Keep historical releases on both shares for older checkouts.

## Recovery

If open fails after node succeeds, rerun the failed job while the artifact
is available. For a new dispatch, use the original recipe SHA and the
original Bundle SHA256 as `reuse_sha256`. This verifies node and copies its
files without rebuilding. For older manual releases, obtain the digest from
an independently verified clean release directory, including `recipe/`:

```bash
cd /path/to/trusted/release
find . -type f -printf '%P\n' | LC_ALL=C sort | xargs -d '\n' sha256sum | sha256sum
```

A conflicting destination requires investigation. Never overwrite it or
take the digest from a suspect copy. Publication is atomic per share.
After partial success the other site can still lack the release.

## One-time setup

- Merge the workflow into the default branch. Create the protected
  `nemu-ref-publish` environment, restrict deployment to `xs-dev`, require
  trusted reviewers and set its variable `NEMU_REF_PUBLISH_ENABLED=true`
  only after those controls are in place. The selected recipe runs code on
  self-hosted runners. Review the SHA independently of its branch name.
- Confirm Linux node and open runners have Python 3, GNU coreutils, Actions
  artifact access and the required access to
  `/nfs/home/share/gem5_ci/ref/releases`. Provision the parent first.
  Restrict write access to trusted publishers at the filesystem level.
  Environment approval alone cannot isolate a writable share from other jobs.
- Node needs Git access to the pinned public repositories, GCC/G++, make,
  flex, bison, ccache and zlib/zstd development packages. Both sites need
  compatible runtime libraries. A new dependency repository needs an entry
  in `DEPS` in the publisher. Versions stay in the lock.
- Run offline installer tests with
  `python3 .github/scripts/test_publish_nemu_ref.py`.
