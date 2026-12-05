# Git: the maintainer owns branches and commits

The maintainer manages every git branch, commit and push in this repository personally
(often from PyCharm). Claude only edits files in the working tree and reads repository state.

Never do any of the following, even when it looks helpful or a skill or workflow suggests it:

- create, switch, rename, delete, or set an upstream on a branch (`git checkout -b`,
  `git switch -c`, `git branch ...`, `--set-upstream-to`, `-u`)
- stage or commit (`git add`, `git commit`, `--amend`)
- push, pull, merge, rebase, cherry-pick, revert, reset, restore, stash, tag
- create or merge pull requests (`gh pr create`, `gh pr merge`)
- create git worktrees
- change git config for branches, remotes or push behaviour

Allowed (read-only): `git status`, `git diff`, `git log`, `git show`, `git blame`,
`git rev-parse`, `git for-each-ref`, `git ls-remote`, `git fetch`.

When work is ready, stop and report:
- the files that changed
- a suggested commit message
- a suggested topic branch name (`topic/miurahr/<name>`), if one is useful

The maintainer then makes the branch, commit and push personally.

Do not get around this policy with other spellings (`git -C ...`, aliases, scripts,
plumbing commands).

## Why

A topic branch that Claude created from `origin/main` tracked `origin/main`. When it was
pushed from PyCharm, a commit went straight to `main` and skipped the pull request.

## Working tree

The maintainer edits files while Claude works. Never discard, overwrite or revert changes
that Claude did not make.
