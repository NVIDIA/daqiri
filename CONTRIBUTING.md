# DAQIRI Contribution Rules

#### Issue Tracking

* All enhancement, bugfix, or change requests must begin with the creation of a [DAQIRI Issue Request](https://github.com/NVIDIA/daqiri/issues).
  * The issue request must be reviewed by DAQIRI engineers and approved prior to code review.

#### Coding Guidelines

- All source code contributions must strictly adhere to the DAQIRI Coding Guidelines.

- In addition, please follow the existing conventions in the relevant file, submodule, module, and project when you add new code or when you extend/fix existing functionality.

- To maintain consistency in code formatting and style, you should also run `clang-format` on the modified sources with the provided configuration file. This applies DAQIRI code formatting rules to:
  - class, function/method, and variable/field naming
  - comment style
  - indentation
  - line length

- Format git changes:
```bash
# Commit ID is optional - if unspecified, run format on staged changes.
git-clang-format --style file [commit ID/reference]
```

- Format individual source files:
```bash
# -style=file : Obtain the formatting rules from .clang-format
# -i : In-place modification of the processed file
clang-format -style=file -i -fallback-style=none <file(s) to process>
```

- Format entire codebase (for project maintainers only):
```bash
find samples components -iname *.h -o -iname *.c -o -iname *.cpp -o -iname *.hpp \
| xargs clang-format -style=file -i -fallback-style=none
```

- Avoid introducing unnecessary complexity into existing code so that maintainability and readability are preserved.

- Try to keep pull requests (PRs) as concise as possible:
  - Avoid committing commented-out code.
  - Wherever possible, each PR should address a single concern. If there are several otherwise-unrelated things that should be fixed to reach a desired endpoint, our recommendation is to open several PRs and indicate the dependencies in the description. The more complex the changes are in a single PR, the more time it will take to review those changes.

- Write commit titles using imperative mood and [these rules](https://chris.beams.io/posts/git-commit/), and reference the Issue number corresponding to the PR. Following is the recommended format for commit texts:

```
[#<Issue Number>] - <Commit Title>

<Commit Body>
```

Enclose the issue reference in square brackets so Git does not treat the title as
a comment when composing or amending a commit in an editor with the default
comment character (`#`).

- Ensure that the build log is clean, meaning no warnings or errors should be present.

- Ensure that all tests pass prior to submitting your code.

- All components must contain accompanying documentation (READMEs) describing the functionality, dependencies, and known issues.
  - See existing `README.md` files in the repository for reference.

- All components must have an accompanying test.
  - If introducing a new component, provide a test to verify the functionality.

- To add or disable functionality:
  - Add a CMake option with a default value that matches the existing behavior.
  - Where entire files can be included/excluded based on the value of this option, selectively include/exclude the relevant files from compilation by modifying `CMakeLists.txt` rather than using `#if` guards around the entire body of each file.
  - Where the functionality involves minor changes to existing files, use `#if` guards.

- Make sure that you can contribute your work to open source (no license and/or patent conflict is introduced by your code). You will need to [sign](#signing-your-work) your commit.

- Thanks in advance for your patience as we review your contributions; we do appreciate them!

#### Testing

Portable Python tests run directly from a source checkout:

```bash
python3 -m venv .venv
.venv/bin/python -m pip install --requirement tests/requirements.txt
.venv/bin/python -m pytest
```

The default invocation collects only `tests/portable/`. Tests importing the compiled
`daqiri` module belong under `tests/bindings/` and require a container built with
`DAQIRI_BUILD_PYTHON=ON`. Build-backed C++ tests belong under `tests/cpp/` and run
through CTest. Tests requiring
a GPU, NIC, hugepages, privileged access, or a particular host topology belong under
`tests/platform/` and are selected by dedicated CI/CD jobs on compatible provisioned
runners. See `tests/README.md` for the container dependency command, supported
invocations, and marker policy.

Build `daqiri_config_validate` in the required project container before running
`scripts/check_pr.sh`. The check script validates the retained and generated configuration
matrices through the production C++ parser and hardware-independent semantic checks. Set
`DAQIRI_CONFIG_VALIDATOR` when the executable is not at `build/tools/daqiri_config_validate`.

When a new example config exercises a configuration form these cases do not cover, add a
representative case to `scripts/check_daqiri_configs.py`. Add a focused fixture for any new
validation rule.

#### Pull Requests

Developer workflow for code contributions is as follows:

1. Developers must first [fork](https://help.github.com/en/articles/fork-a-repo) the [upstream](https://github.com/NVIDIA/daqiri) DAQIRI repository.

2. Git clone the forked repository and push changes to the personal fork.

```bash
git clone https://github.com/YOUR_USERNAME/YOUR_FORK.git daqiri
# Checkout the targeted branch and commit changes
# Push the commits to a branch on the fork (remote).
git push -u origin <local-branch>:<remote-branch>
```

3. Once the code changes are staged on the fork and ready for review, a [Pull Request](https://help.github.com/en/articles/about-pull-requests) (PR) can be [requested](https://help.github.com/en/articles/creating-a-pull-request) to merge the changes from a branch of the fork into a selected branch of upstream.
   * Exercise caution when selecting the source and target branches for the PR. Note that versioned releases of DAQIRI are posted to `release/` branches of the upstream repo.
   * Creation of a PR kicks off the code review process.
   * At least one DAQIRI engineer will be assigned for the review.
   * While under review, mark your PRs as work-in-progress by prefixing the PR title with `[WIP]`.

4. Before opening or updating every PR, run `scripts/check_pr.sh`; add
   `--diagrams` if the PR changes anything under `docs/images/packet_diagrams/`, and
   `--docker-base` if it changes the Docker base stage. Combine both flags when both
   areas change. GitHub Actions retains only the automated documentation build,
   deployment, documentation-specific validators, and a narrow Blossom CI wrapper
   that dispatches or monitors Jenkins Blossom.
   Other portable checks run locally. Platform-dependent behavior belongs in dedicated
   CI/CD jobs on compatible provisioned runners; until a required platform job exists,
   it must still be verified manually by the developer and/or DAQIRI engineer reviewing
   the code before the corresponding issue is closed.

#### Automated PR Review (Greptile)

Every pull request to `NVIDIA/daqiri` is reviewed automatically by [Greptile](https://www.greptile.com/) before a human reviewer picks it up. Greptile reads the project rules in `.greptile/` (`config.json`, `rules.md`, `files.json`) and posts inline review comments and a summary on the PR.

What Greptile is configured to flag (non-exhaustive — see `.greptile/config.json` and `.greptile/rules.md` for the full list):

- Commits missing a `Signed-off-by:` trailer (DCO).
- Commit titles that do not follow `[#<Issue Number>] - <Title>`.
- C/C++/CUDA changes that are not `clang-format` clean against the repo's `.clang-format`.
- Code paths that allocate a `BurstParams` (`get_rx_burst`, `get_tx_burst`, `create_*_burst_params`) but miss a matching free on some exit path — this drains the mempool and causes silent NIC drops.
- New engine logic that branches on engine type or reaches into engine-specific structs from `src/common*` instead of going through the `daqiri::Engine` virtual interface.
- Changes to the `DAQIRI_ENGINE` socket → rdma rule in `src/CMakeLists.txt` that break the invariant.
- New optional features wrapped in whole-file `#ifdef` blocks instead of being gated behind a CMake option (per the rule above in this file).
- Changed user-facing behavior that leaves a specific documented statement, example, or command stale, or lacks a needed API/configuration reference entry. Apply the page scopes and conditional checks in `.claude/rules/docs-sync.md`; source paths identify docs to inspect, not files that must always be edited.

Workflow expectations:

- Greptile runs on every push to a PR (`triggerOnUpdates: true`), so you can iterate and watch its comments update.
- It posts a GitHub status check rather than a "X files reviewed, no comments" message — a green check means it ran and had nothing critical to say.
- Greptile comments are advisory. A human DAQIRI engineer still owns merge approval. If you disagree with a Greptile comment, reply on the thread and a maintainer will arbitrate.
- To suppress Greptile while a PR is in flight, use the existing `[WIP]` title prefix from the Pull Requests section above — `.greptile/config.json` lists `[WIP]` / `WIP:` (case variants) under `ignoreKeywords`, so titled PRs are skipped until the prefix is removed. Draft PRs are also skipped (`triggerOnDrafts: false`) for contributors who prefer GitHub's draft mechanism.

If you are adding a new project-wide convention, please update `.greptile/rules.md` (or add a structured rule to `.greptile/config.json`) in the same PR so the bot keeps up with the humans.

#### Signing Your Work

* We require that all contributors "sign-off" on their commits. This certifies that the contribution is your original work, or you have rights to submit it under the same license, or a compatible license.
  * Any contribution which contains commits that are not Signed-Off will not be accepted.

* To sign off on a commit you simply use the `--signoff` (or `-s`) option when committing your changes:
```bash
$ git commit -s -m "[#42] - Add cool feature"
```
This will append the following to your commit message:
```
Signed-off-by: Your Name <your@email.com>
```

* Full text of the DCO:

```
Developer Certificate of Origin
Version 1.1

Copyright (C) 2004, 2006 The Linux Foundation and its contributors.
1 Letterman Drive
Suite D4700
San Francisco, CA, 94129

Everyone is permitted to copy and distribute verbatim copies of this
license document, but changing it is not allowed.
```

```
Developer's Certificate of Origin 1.1

By making a contribution to this project, I certify that:

(a) The contribution was created in whole or in part by me and I have
    the right to submit it under the open source license indicated in
    the file; or

(b) The contribution is based upon previous work that, to the best of
    my knowledge, is covered under an appropriate open source license
    and I have the right under that license to submit that work with
    modifications, whether created in whole or in part by me, under
    the same open source license (unless I am permitted to submit
    under a different license), as indicated in the file; or

(c) The contribution was provided directly to me by some other person
    who certified (a), (b) or (c) and I have not modified it.

(d) I understand and agree that this project and the contribution are
    public and that a record of the contribution (including all
    personal information I submit with it, including my sign-off) is
    maintained indefinitely and may be redistributed consistent with
    this project or the open source license(s) involved.
```
