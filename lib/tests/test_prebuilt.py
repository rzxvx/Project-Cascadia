"""Offline tests for prebuilt downloads. Never contact a release server."""
from contextlib import redirect_stderr
import hashlib
import http.client
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest
from unittest import mock
import urllib.error

spec = importlib.util.spec_from_file_location('prebuilt', Path(__file__).resolve().parents[1] / 'prebuilt.py')
prebuilt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prebuilt)

URL = 'https://release.invalid/image'


class Reply(io.BytesIO):
    def __init__(self, body=b'', content_range=None, status=200):
        super().__init__(body)
        self.status = 206 if content_range is not None else status
        self.headers = {'Content-Range': content_range}


class Downloads(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.dest = Path(directory.name) / 'image'
        self.part = self.dest.with_suffix('.part')
        self.patch(prebuilt, 'TLS', new=object())
        self.open = self.patch(prebuilt.urllib.request, 'urlopen')
        self.sleep = self.patch(prebuilt.time, 'sleep')
        silent = redirect_stderr(io.StringIO())
        silent.__enter__()
        self.addCleanup(silent.__exit__, None, None, None)

    def patch(self, obj, name, **kwargs):
        patcher = mock.patch.object(obj, name, **kwargs)
        self.addCleanup(patcher.stop)
        return patcher.start()

    def fetch(self, *answers):
        # A finite sequence makes a regression fail immediately, even without a retry limit.
        self.open.side_effect = answers
        prebuilt.fetch(URL, str(self.dest), 6)

    def test_empty_is_bounded(self):
        with self.assertRaisesRegex(SystemExit, 'resume'):
            self.fetch(*(Reply() for _ in range(6)))
        self.assertEqual(6, self.open.call_count)
        self.assertEqual([mock.call(i) for i in (2, 4, 6, 8, 10)], self.sleep.call_args_list)
        self.assertFalse(self.dest.exists())

    def test_partial_response_then_resume(self):
        self.fetch(Reply(b'abc'), Reply(b'def', 'bytes 3-5/6'))
        self.assertEqual(self.open.call_args[0][0].get_header('Range'), 'bytes=3-')
        self.assertEqual(self.dest.read_bytes(), b'abcdef')
        self.assertFalse(self.part.exists())

    def test_complete_ranges_do_not_exhaust_retries(self):
        # A server may cap each successful Range response.
        self.part.write_bytes(b'a')
        self.open.side_effect = [Reply(bytes([value]), 'bytes %d-%d/8' % (i, i))
                                 for i, value in enumerate(b'bcdefgh', 1)]
        prebuilt.fetch(URL, str(self.dest), 8)
        self.sleep.assert_not_called()
        self.assertEqual(self.dest.read_bytes(), b'abcdefgh')

    def test_mixed_failures_preserve_partial_for_next_run(self):
        self.dest.write_bytes(b'old')
        with self.assertRaisesRegex(SystemExit, 'resume'):
            self.fetch(Reply(b'abc'), TimeoutError(), http.client.IncompleteRead(b''),
                       Reply(b'', 'bytes 3-5/6'), urllib.error.URLError('offline'), Reply(b'abc'))
        self.assertEqual(self.dest.read_bytes(), b'old')
        self.assertEqual(self.part.read_bytes(), b'abc')
        self.fetch(Reply(b'def', 'bytes 3-5/6'))
        self.assertEqual(self.dest.read_bytes(), b'abcdef')

    def test_server_keeps_ignoring_range(self):
        with self.assertRaisesRegex(SystemExit, 'resume'):
            self.fetch(*(Reply(b'ab') for _ in range(6)))
        self.assertEqual(self.part.read_bytes(), b'ab')
        self.fetch(Reply(b'abcdef'))
        self.assertEqual(self.dest.read_bytes(), b'abcdef')

    def test_bad_range_cannot_poison_prefix(self):
        self.part.write_bytes(b'abc')
        self.fetch(Reply(b'xxx', 'bytes 0-2/6'), Reply(b'yyy', 'bytes 3-5/9'),
                   Reply(b'zzz', status=206), Reply(b'def', 'bytes 3-5/6'))
        self.assertEqual(self.dest.read_bytes(), b'abcdef')

    def test_oversized_body_never_replaces_destination(self):
        self.dest.write_bytes(b'old')
        with self.assertRaisesRegex(SystemExit, 'resume'):
            self.fetch(*(Reply(b'abcdefg') for _ in range(6)))
        self.assertEqual(self.dest.read_bytes(), b'old')

    def test_empty_restart_preserves_previous_prefix(self):
        self.part.write_bytes(b'abc')
        with self.assertRaisesRegex(SystemExit, 'resume'):
            self.fetch(*(Reply() for _ in range(6)))
        self.assertEqual(self.part.read_bytes(), b'abc')

    def test_oversized_at_chunk_boundary(self):
        self.patch(prebuilt, 'CHUNK', new=3)
        self.fetch(Reply(b'abcdefg'), Reply(b'def', 'bytes 3-5/6'))
        self.assertEqual(self.open.call_args[0][0].get_header('Range'), 'bytes=3-')
        self.assertEqual(self.dest.read_bytes(), b'abcdef')

    def test_certificate_errors_are_not_retried(self):
        with self.assertRaisesRegex(SystemExit, 'certificate authority'):
            self.fetch(urllib.error.URLError('CERTIFICATE_VERIFY_FAILED'))
        self.sleep.assert_not_called()

    def test_sha256_still_required(self):
        self.open.side_effect = [Reply(b'abcdeg')]
        item = dict(size=6, sha256=hashlib.sha256(b'abcdef').hexdigest(), name='image', url=URL)
        with self.assertRaisesRegex(SystemExit, 'sha256'):
            prebuilt.get_file(item, str(self.dest))
        self.assertFalse(self.dest.exists())


if __name__ == '__main__':
    unittest.main()
