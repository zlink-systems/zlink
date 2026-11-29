// SPDX-License-Identifier: MPL-2.0

const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');
const test = require('node:test');

const nodeRoot = path.resolve(__dirname, '../../..');

for (const suite of ['single', 'multi']) {
  test(`${suite} CLI report writing retains Node reports and preserves other files`, (t) => {
    const root = fs.mkdtempSync(path.join(os.tmpdir(), `node-${suite}-report-retention-`));
    t.after(() => fs.rmSync(root, { recursive: true, force: true }));

    const keepCount = suite === 'multi' ? 7 : 100;
    const reportDir = path.join(root, 'perf', 'results', suite, 'report');
    fs.mkdirSync(reportDir, { recursive: true });
    for (let index = 0; index < keepCount + 3; index += 1) {
      const stamp = String(index).padStart(6, '0');
      fs.writeFileSync(
        path.join(reportDir, `perf_node_${suite}_linux_20000101_${stamp}.txt`),
        'old report'
      );
    }
    for (let index = 0; index < 2; index += 1) {
      fs.writeFileSync(path.join(reportDir, `perf_c_${suite}_linux_20000101_${index}.txt`), 'foreign');
    }

    const cli = path.join(nodeRoot, 'dist-tools', 'perf', suite, 'run_benchmarks.js');
    const result = spawnSync(process.execPath, [cli, '--pattern', ' '], {
      cwd: root,
      encoding: 'utf8',
      env: { ...process.env, PERF_RESULTS_MAX_FILES: String(keepCount) }
    });
    assert.equal(result.status, 0, `${result.stdout}\n${result.stderr}`);

    const nodeReports = fs.readdirSync(reportDir).filter((name) => name.startsWith('perf_node_'));
    const cReports = fs.readdirSync(reportDir).filter((name) => name.startsWith('perf_c_'));
    assert.equal(nodeReports.length, keepCount);
    assert.equal(cReports.length, 2);
  });
}
