"""Run the standalone bridge's production firmware checks on the host."""
import argparse
import subprocess
import sys
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--zig', type=Path)
    parser.add_argument('--cxx', default='g++')
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    compiler_flag = ['--zig', str(args.zig)] if args.zig else ['--cxx', args.cxx]
    subprocess.run([sys.executable, str(here / 'test_scheduler.py'), *compiler_flag], check=True)
    with tempfile.TemporaryDirectory(prefix='surgearrest-test-') as directory:
        compiler = [str(args.zig), 'c++'] if args.zig else [args.cxx]
        for name in ('delivery', 'read', 'diagnostics'):
            executable = Path(directory) / f'test_{name}.exe'
            subprocess.run(compiler + ['-std=c++17', '-Wall', '-Wextra', '-Werror',
                '-I' + str(here / 'include'), str(here / f'tests/test_{name}.cpp'),
                '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)


if __name__ == '__main__':
    main()
