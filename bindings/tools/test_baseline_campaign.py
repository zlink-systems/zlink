"""Regression tests for baseline campaign result handling."""

import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import baseline_campaign as campaign

THROUGHPUT = 'RESULT,current,PUBSUB,tcp,64,throughput,100\n'
INVALID_LATENCY = (
    'RESULT,current,PUBSUB,tcp,64,latency,invalid:receiver_not_caught_up_by_deadline\n'
)


class BaselineCampaignTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.args = SimpleNamespace(
            out=Path(temp.name),
            suite='multi',
            duration=60,
            timeout=None,
            worktree=Path(temp.name),
            core_version='1.26.0',
            core_dir=Path(temp.name),
            c_build_dir=None,
            langs=['java'],
            patterns=['PUBSUB'],
            transports=['tcp'],
            sizes=[64],
        )
        self.cell = ('java', 'PUBSUB', 'tcp', 64)
        self.directory = campaign.result_dir(self.args, *self.cell)
        self.directory.mkdir(parents=True)
        self.log = self.directory / 'lang.log'

    def test_only_explicit_unsupported_results_are_classified_as_unsupported(self):
        for message, expected in (
            ('    Testing tcp: unsupported Done\n- unsupported: 0\n', '미지원'),
            ('UNSUPPORTED,current,PUBSUB,tcp\n', '미지원'),
            ('- unsupported: 10\n', '미지원'),
            ('Error: --clean is not supported by Python perf.\n', 'failed'),
            ('Error: unsupported pattern: PUBSUB\n', 'failed'),
            ('SKIP,current,PUBSUB,tcp,memory_guard:clients=100\n', 'failed'),
        ):
            with self.subTest(message=message):
                self.log.write_text(message)
                self.assertEqual(campaign.parse(self.log)['status'], expected)

    def test_resume_recovers_invalid_latency_and_uses_its_throughput_in_report(self):
        self.log.write_text(THROUGHPUT + INVALID_LATENCY)
        (self.directory / 'lang.json').write_text(
            json.dumps({'status': '미지원', 'throughput': 100, 'latency': None, 'returncode': 0})
        )
        (self.directory / 'c.json').write_text(
            json.dumps({'status': 'complete', 'throughput': 200, 'latency': 0.1})
        )
        with patch.object(campaign, 'gated_run') as run:
            info = campaign.execute(self.args, Path('/core'), 'java', 'lang', 'PUBSUB', 'tcp', 64)
            run.assert_not_called()
        self.assertEqual(info['status'], 'latency_invalid')
        self.assertIsNone(info['latency'])
        self.assertEqual(campaign.ratio_for(self.args, *self.cell), 50)
        campaign.write_report(self.args)
        report = (self.args.out / 'multi/report.md').read_text()
        self.assertIn('50.0%', report)
        self.assertIn('latency_invalid/C:complete', report)

    def test_invalid_latency_without_throughput_and_hangs_are_not_usable(self):
        self.log.write_text(INVALID_LATENCY)
        self.assertEqual(campaign.parse(self.log)['status'], 'failed')
        self.log.write_text(THROUGHPUT + INVALID_LATENCY)
        (self.directory / 'lang.json').write_text(
            json.dumps({'status': 'hang', 'throughput': 100, 'returncode': 124})
        )
        (self.directory / 'c.json').write_text(
            json.dumps({'status': 'complete', 'throughput': 200, 'latency': 0.1})
        )
        self.assertIsNone(campaign.ratio_for(self.args, *self.cell))

    def test_fresh_invalid_latency_survives_runner_exit_unless_it_timed_out(self):
        for returncode, role, expected in ((1, 'lang', 'latency_invalid'), (124, 'c', 'hang')):
            with self.subTest(returncode=returncode):

                def run_case(_cmd, _cwd, _env, _timeout, output):
                    output.write(THROUGHPUT + INVALID_LATENCY)
                    return returncode

                with patch.object(campaign, 'gated_run', side_effect=run_case):
                    result = campaign.execute(
                        self.args, Path('/core'), 'java', role, 'PUBSUB', 'tcp', 64
                    )
                self.assertEqual(result['status'], expected)
                stored = json.loads((self.directory / f'{role}.json').read_text())
                self.assertEqual(stored['status'], expected)

    def test_pubsub_timeout_covers_large_tls_and_sequential_dotnet_waits(self):
        env = {'PERF_MULTI_LATENCY_DURATION_SECONDS': '60'}
        self.assertGreater(
            campaign.case_timeout_seconds(self.args, 'PUBSUB', 'tcp', 64, env),
            6 * (60 + 2 * 60 + 75) + 60 + 60 + 2 * 60,
        )
        env['PERF_MULTI_TIMEOUT_SECONDS'] = '1000'
        self.assertGreater(
            campaign.case_timeout_seconds(self.args, 'PUBSUB', 'wss', 131072, env),
            7 * (1000 + 2 * 60) + 60,
        )
        self.args.duration = 600
        env = {'PERF_MULTI_LATENCY_DURATION_SECONDS': '1'}
        secure = campaign.case_timeout_seconds(self.args, 'PUBSUB', 'tls', 131072, env)
        plain = campaign.case_timeout_seconds(self.args, 'PUBSUB', 'tcp', 131072, env)
        self.assertGreater(secure, 7382 + 60)
        self.assertGreater(secure, plain)


if __name__ == '__main__':
    unittest.main()
