"""Arabic in the menus: tools/test_menu_rtl.cpp, with the bundled fonts and without game files."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
FONTS = ROOT / 'third_party' / 'fonts'
IMGUI = [f'third_party/imgui/{n}.cpp' for n in ('imgui', 'imgui_draw', 'imgui_tables', 'imgui_widgets')]
# Not on Windows: MSYS2's clang has no sanitizers in UCRT64.
SANITIZE = [] if os.name == 'nt' else ['-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
LIBS = ['-limm32', '-lgdi32', '-ldwmapi'] if os.name == 'nt' else []
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('menu-rtl-test.exe' if os.name == 'nt' else 'menu-rtl-test')
    subprocess.run(shlex.split(os.environ.get('CXX', 'clang++')) +
                   ['-std=c++17', '-O1', *SANITIZE, '-Ithird_party/imgui', '-Iruntime', '-Iruntime/ui', '-x', 'c++',
                    'tools/test_menu_rtl.cpp', 'runtime/ui/i18n_rtl.mm', *IMGUI, *LIBS, '-o', str(exe)],
                   cwd=ROOT, check=True)
    subprocess.run([str(exe), str(FONTS / 'Baloo2' / 'Baloo2-SemiBold.ttf'), str(FONTS / 'DejaVu' / 'DejaVuSans.ttf')],
                   check=True, timeout=120)
