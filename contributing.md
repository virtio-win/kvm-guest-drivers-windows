# Contributing to virtio-win

We love your input! We want to make contributing to this project as easy and transparent as possible, whether it's:

- Reporting a bug
- Discussing the current state of the code
- Submitting a fix
- Proposing new features

## We Develop with Github
We use GitHub to host code, to track issues and feature requests, as well as accept pull requests.

## We Use [Github Flow](https://guides.github.com/introduction/flow/index.html), So All Code Changes Happen Through Pull Requests
Pull requests are the best way to propose changes to the codebase (we use [Github Flow](https://guides.github.com/introduction/flow/index.html)). We actively welcome your pull requests:

1. Fork the repo and create your branch from `master`.
2. If you've added code that should be tested, add tests.
3. If you've added new driver, changed usage, or made some nontrivial changes - update the documentation.
4. Ensure the test suite passes.
5. Don't forget to add "Signed-off-by: Your Name <your@email_domain.com>" line in the commit message, e.g. with `git commit -s`
6. If you are a Red Hat contributor, you MUST include the [Jira](https://issues.redhat.com/) key in the commit message.
7. If you are NOT a Red Hat contributor, but know of a relevant Jira key, please include it in the commit message.
8. Make every commit self-contained and final before you push: see [Keep the commit history clean](#keep-the-commit-history-clean).
9. Push your local commits to the remote branch, e.g. with `git push --branches --verbose`
10. Create that pull request!
<details>
<summary><ins>Examples of including the Jira key in the commit message</ins></summary>
<br>

Prefix commit messages with the Jira key first, followed by a reference to the relevant component, followed by a short description, e.g.:
- RHELMISC-8923: NetKVM: Implementing dynamic NDIS version support
- RHELMISC-8923: [NetKVM] Implementing dynamic NDIS version support

These can be issued from the command line using the following syntax:
```
git commit -s -m "RHELMISC-8923: [NetKVM] Implementing dynamic NDIS version support" -m "First line body content\nMore body content"
```

...or manually in the system editor, using:
```
git commit -s -e
```

...or use the CLI multiline editor, e.g:
```
git commit -s -m "RHELMISC-8923: [NetKVM] Implementing dynamic NDIS version support
First line body content
More body content"
```

In the examples above, the `-s` parameter causes `git` to include the _Signed-off-by_ signature in the commit message.
</details>

## Keep the commit history clean
Pull requests are merged with **rebase**. Every commit in your pull request lands on `master` exactly as you submitted it, and no squash happens at merge time. So the commits in your branch *are* the project history, and each of them has to be in its final form.

**Each commit should:**
- contain one logical change. Keep refactoring, formatting-only changes and functional fixes in separate commits, and don't mix unrelated changes (for example a fix for another driver) into the same pull request;
- build on its own and keep the drivers working, so that `git bisect` lands on meaningful commits;
- have a message that explains *what* changed and *why*, with the `Signed-off-by` line and, where applicable, the Jira key (see the steps above).

**When you address review comments, update your existing commits instead of adding new ones.** Commits such as "Address review comments", "Fix typo" or "Fix build" must not end up in `master`. Fold each fix into the commit it belongs to, then force-push the same branch. The pull request updates automatically; don't open a new one.

<details>
<summary><ins>How to rework commits with <code>git rebase -i</code></ins></summary>
<br>

The examples assume a clone of your fork, with your fork as `origin` and the virtio-win repository as `upstream`:
```
git remote add upstream https://github.com/virtio-win/kvm-guest-drivers-windows.git
```
Replace `<branch>` with the name of your pull request branch.

Fix up a commit with the review change, then squash it in:
```
git fetch upstream
git add -p                                   # stage the review fix
git commit --fixup=<sha-of-the-commit-it-fixes>
git rebase -i --autosquash upstream/master   # folds the fixup into its commit
git push --force-with-lease origin <branch>  # updates the pull request
```
Mark new files with `git add -N <file>` first, so that `git add -p` offers them too.

Or rework the series by hand: run `git rebase -i upstream/master`, then mark commits as `squash`/`fixup` to merge them, `reword` to edit a message, or `edit` to change a commit's content.

If the change only touches the last commit:
```
git add -p                                   # stage the review fix
git commit --amend
git push --force-with-lease origin <branch>
```

Before pushing, check the result with `git log --oneline upstream/master..HEAD`: it should show only the final commits you want merged.
</details>

**Keep your branch up to date by rebasing, not merging.** Use `git fetch upstream && git rebase upstream/master` (with `upstream` being the virtio-win repository, as above), then `git push --force-with-lease origin <branch>`. Don't use `git merge master`, so the pull request contains no merge commits. Rebase when a maintainer asks for it or when the pull request has conflicts.

After a force-push, a short comment saying what changed in each commit helps reviewers. CI runs again on the new head; for external contributors a maintainer re-triggers it.

## Any contributions you make will be under the BSD 3-Clause License
In short, when you submit code changes, your submissions are understood to be under the same [BSD 3-Clause License](https://github.com/virtio-win/kvm-guest-drivers-windows/blob/master/LICENSE) that covers the project. Feel free to contact the maintainers if that's a concern.

## Report bugs using Github's [issues](https://github.com/virtio-win/kvm-guest-drivers-windows/issues)
We use GitHub issues to track public bugs. Report a bug by [opening a new issue](https://github.com/virtio-win/kvm-guest-drivers-windows/issues/new); it's that easy!

## Write bug reports with detail, background, and sample code
**Great Bug Reports** tend to have:

- A quick summary and/or background
- Steps to reproduce
  - Be specific!
  - Give sample code if you can.
- Driver version or commit hash that was used to build the driver
- QEMU command line
- What you expected would happen
- What actually happens
- Notes (possibly including why you think this might be happening, or stuff you tried that didn't work)

People *love* thorough bug reports.

## Use a Consistent Coding Style

* We use clang-format tool to check code style.
* In project we have two different code styles:
   - Style config file for Windows driver: `/.clang-format`
   - Style config file for VirtIO library: `/VirtIO/.clang-format`
* To run code style check locally on Linux or Windows (with MSYS or cygwin) use the `Tools/clang-format-helper.sh` helper
   - on Linux, the helper uses `clang-format-16` from PATH (because EWDK Win11 24H2 contains clang-format version 16.0.5)
   - on Windows, the helper uses `clang-format` from EWDK Win11 24H2

* Usage for clang-format helper tool:
   ```bash
   bash Tools/clang-format-helper.sh <check|format> <target directory> <path to .clang-format file> <exclude regexp> <include regexp>
   ```

   <details>
   <summary>More information on positional arguments and defaults...</summary>
   <br>

   Positional parameters:

   * 1\. Action: `check` or `format`. Required.
   * 2\. Directory to perform action. Required.
   * 3\. Path to .clang-format file (default: `${2}/.clang-format`)
   * 4\. Exclude regexp (default: `^$`)
   * 5\. Include regexp (default: `^.*\.((((c|C)(c|pp|xx|\+\+)?$)|((h|H)h?(pp|xx|\+\+)?$)))$`)
   
     Note: to use a default parameter use two single quotes, i.e. `''`
   </details>

   <details>
   <summary>Usage Examples</summary>
   <br>

   For all Windows drivers:
   
   ```bash
   bash Tools/clang-format-helper.sh check '.' '' './VirtIO'
   ```
   For `vioscsi` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './vioscsi' './.clang-format' '.*/*trace.h|.*/wpp_.*_path.*.h' ''
   ```
   For `VirtIO` library:
   
   ```bash
   bash Tools/clang-format-helper.sh check 'VirtIO' '' ''
   ```
   For `NetKVM` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './NetKVM' './.clang-format' './Common/trace.h|./Common/virtio_net.h|./linux/if_ether.h'
   ```
   For `pvpanic` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './pvpanic' './.clang-format' './pvpanic/trace.h'
   ```
   For `viocrypt` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './viocrypt' './.clang-format' './sys/Wpptrace.h'
   ```
   For `viofs` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './viofs' './.clang-format' './pci/trace.h|./shared/fuse.h|./svc/scope_exit.h'
   ```
   For `viogpu` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './viogpu' './.clang-format' './viogpudo/trace.h'
   ```
   For `vioinput` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './vioinput' './.clang-format' './sys/trace.h'
   ```
   For `viomem` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './viomem' './.clang-format' './sys/trace.h'
   ```
   For `viorng` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './viorng' './.clang-format' './viorng/trace.h'
   ```
   For `vioserial` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './vioserial' './.clang-format' './sys/trace.h'
   ```
   For `viosock` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './viosock' './.clang-format' './lib/trace.h|./sys/trace.h|./viosock-wsk-test/wpp-trace.h|./wsk/wpp-trace.h'
   ```
   For `viostor` driver:
   
   ```bash
   bash Tools/clang-format-helper.sh check './viostor' './.clang-format' './virtio_stor_trace.h'
   ```
   </details>

## HCK\HLK tests
* The contributions should pass Microsoft certification tests. We are running CI to check that the changes in the pull request can pass. If you submit a lot of PRs, you can setup AutoHCK on your premises to test your code changes: [auto-hck setup](https://github.com/HCK-CI/HCK-CI-DOCS/blob/master/installing-hck-ci-from-scratch.txt)

## License
By contributing, you agree that your contributions will be licensed under BSD 3-Clause License.
