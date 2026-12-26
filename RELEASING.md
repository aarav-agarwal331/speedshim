# Releasing

One-time setup (5 minutes):

1. Make an account on https://pypi.org and turn on 2FA.
2. Go to https://pypi.org/manage/account/publishing/ and add a "pending publisher":
   - PyPI project name: `speedshim`
   - Owner: your GitHub username, Repository: `speedshim`
   - Workflow: `release.yml`, Environment: `pypi`
3. On GitHub: repo Settings > Environments > New environment > `pypi`.

Every release after that:

1. Bump `version` in `pyproject.toml` and `src/speedshim/__init__.py`, add a line to CHANGELOG.md.
2. Commit, then on GitHub: Releases > Draft a new release > tag `vX.Y.Z` > Publish.
3. The `release` workflow builds about 40 wheels, tests all but the Windows ARM and musllinux ones, and uploads them to PyPI.
