# Release process

A release tag is created only on a commit that passed every test. Do not push
`vX.Y.Z` tags by hand.

## Steps

1. Bump the version in `app/CMakeLists.txt` (`APP_VERSION_MAJOR/MINOR/PATCH`)
   on `main` and let `build.yml` pass on that commit (build, unit tests,
   simulator smoke test).
2. Start the **Release** workflow:

   ```bash
   gh workflow run release.yml --repo hardwario/sticker-firmware --ref main \
       -f version=v2.1.0 -f ref=main
   ```

   or Actions → Release → Run workflow.
3. The workflow (`.github/workflows/release.yml`):
   - **prepare** – the version is `vX.Y.Z`, the tag does not exist,
     `app/CMakeLists.txt` builds that version and `build.yml` succeeded on the
     commit;
   - **test** – the full simulator scenarios (`sim-full.yml`, `tests/sim`) on
     the commit;
   - **tag** – creates the tag on that exact commit and starts `build.yml` on
     the tag. Its `release` job builds the images and creates the GitHub
     release with the hex files, `decoder.tts.js` and `SHA256SUMS`.

If any step fails, no tag exists: fix on `main` and run the workflow again.
A tag is never deleted or moved. If a published release turns out bad, release
`vX.Y.Z+1`. Release candidates are tested with the same workflow first and
then follow the HW part of `doc/automated-test-playbook.md`.

## Simulator full test

`sim-full.yml` runs the pytest scenarios in `tests/sim` against the
application on `native_sim` (`doc/simulator.md`). It runs:

- every night at 02:15 UTC (03:15 CET in winter, 04:15 CEST in summer), if
  `main` changed since the last successful nightly run (GitHub may start
  scheduled runs a few minutes late). There is one cron entry on purpose: a
  run skipped by a second entry still counts as a successful nightly run of
  that commit, so the next night would skip it as already tested;
- on demand: Actions → Simulator full test → Run workflow (optional `pytest -k`
  filter), or `gh workflow run sim-full.yml --ref main -f filter=clock`;
- as the gate of the Release workflow.

Locally:

```bash
cd app && west build -p always -b native_sim/native/64 -d build-sim && cd ..
pip install -r scripts/sim/requirements.txt pytest
python -m pytest tests/sim -v --exe app/build-sim/zephyr/zephyr.exe --log-dir sim-logs
```

The scenarios cover what the simulator can (configuration, LoRaWAN EU868, P2P,
NFC, sensors, alarms, clock); power, US915/AU915, real network servers and the
phone stay HW tests (`doc/automated-test-playbook.md`).
