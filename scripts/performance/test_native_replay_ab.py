"""Control-flow regressions for the Native replay comparator."""
import unittest
from pathlib import Path
from unittest.mock import call, patch

import native_replay_ab as ab


class ReplayControls(unittest.TestCase):
    def test_independent_controls_use_identical_options(self):
        arm = ('reference', Path('bin'), ['native_lazy_resolve=false'])
        capture = Path('frames.x360nfc')
        args = object()
        with patch.object(ab, 'replay', return_value=([], [], 'same')) as replay:
            self.assertEqual(ab.stable_reference(arm, capture, args), 'same')
            self.assertEqual(replay.call_args_list, [call(arm[1], capture, args, arm[2])] * 2)

    def test_divergence_stops_before_comparison(self):
        argv = ['replay', '--baseline', 'a', '--candidate', 'b',
                '--capture', 'frames.x360nfc', '--output', 'unused.json']
        for sequence, message in [
                (['a', 'b'], 'unstable reference'),
                (['a', 'a', 'b'], 'baseline round 1'),
                (['a', 'a', 'a', 'b'], 'candidate round 1')]:
            with self.subTest(sequence=sequence), patch('sys.argv', argv), patch.object(
                    ab, 'replay', side_effect=[([], [], digest) for digest in sequence]) as replay:
                with self.assertRaisesRegex(ab.NotEquivalent, message):
                    ab.main()
                self.assertEqual(replay.call_count, len(sequence))


if __name__ == '__main__':
    unittest.main()
