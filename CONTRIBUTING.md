# Contributing

Thanks for helping with Embroidery Connect. These guidelines keep changes easy to review and safe for the people whose designs live on these devices.

## Before you start

- **Small fix?** Open a pull request directly.
- **New feature, API change or a big redesign?** Open an issue first and describe what you want to do. A quick agreement saves a rewrite later.
- **Choosing between options** (a logo, a layout, a name)? Put them side by side in an issue, as in #4, and let the maintainer pick.
- **Tried it on a board or machine?** Please open an issue with the machine model, the board and what you saw, even if it worked. The README's compatibility tables come from these reports.

## Pull requests

- Base your branch on `main` and open the pull request against `main`.
- One topic per pull request. A refactor, a feature and a wording sweep are three pull requests.
- If your work builds on another open pull request, say so at the top of the description and name the commit that belongs to this one. Stacked pull requests are merged with merge commits, so keep the shared commits unchanged.
- In the description, say what changed and why, and how you tested it (see below). A screenshot or short GIF helps for anything visible.
- Write `Closes #N` when it resolves an issue.
- Keep the branch up to date with `main` yourself if it falls behind. Rebasing before review is fine; once someone has reviewed it, add commits instead of force-pushing.

## Commits

- Write the subject as a short imperative sentence: `Let each device be renamed from its web page`, `Warn when the drive is FAT12`.
- An area prefix is welcome when it helps: `Web page: show used and free space`, `README: ...`.
- Use the body to explain why, when the subject doesn't say it.
- Don't commit build output, `sdkconfig`, `managed_components/`, `dependencies.lock` or logs; `.gitignore` covers them.

## Testing

There are no automated tests yet, so the description is the test record.

- **Firmware:** build every board the change can affect (`s3_zero`, `t_dongle_s3`, `generic_headless`, see the README). Say which boards you flashed and which machine you tried.
- **Web pages:** test against a device or a local mock of the API, in light and dark theme, and at phone width.
- **Say what you didn't test.** "Built for all boards, tested on an S3-Zero only" is a perfectly good answer.

## Things to keep

- **The user's files come first.** Uploads are received completely, written to a temp file, read back and verified before the machine sees them. Changes to `storage.c` or the upload path get extra scrutiny.
- **The pages work offline and stay small.** The web page and setup page are built into the firmware: everything inline, no external fonts, scripts or images.
- **The HTTP API is shared** with ZigZag Studio and `tools/manager.html`. Discuss breaking changes in an issue first, and update the README's API table in the same pull request as the change.
- **Plain, friendly wording.** Users are embroiderers, not engineers. The pages say "device".

## AI assistance

Using an AI coding assistant is fine. You remain the author: read and understand what you submit, test it as above, and keep the description honest about what was and wasn't verified. Agent-specific guidance is in [AGENTS.md](AGENTS.md).

## Licence

Contributions are accepted under the project's [MIT licence](LICENSE).
