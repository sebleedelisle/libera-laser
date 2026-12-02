"""Exercise a fresh-checkout cache restore with the actual CMake build tool."""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest

spec = importlib.util.spec_from_file_location('cache', Path(__file__).with_name('cache.py'))
cache = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cache)


class IncrementalTests(unittest.TestCase):
    def test_restored_build_reuses_objects_and_rebuilds_changed_inputs(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            (root / 'CMakeLists.txt').write_text('''cmake_minimum_required(VERSION 3.21)
project(CacheProbe LANGUAGES CXX)
configure_file(identity.h.in generated/identity.h @ONLY)
add_library(core STATIC core.cpp)
add_executable(probe main.cpp)
target_include_directories(probe PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(probe PRIVATE core)
''')
            (root / 'identity.h.in').write_text('#define BUILD_NUMBER @BUILD_NUMBER@\n')
            (root / 'core.cpp').write_text('int value() { return 1; }\n')
            (root / 'main.cpp').write_text('#include "identity.h"\nint value(); int main(){return value() + BUILD_NUMBER - 2;}\n')
            inputs = [(p.name,p) for p in root.iterdir()]
            def run(*args):
                result = subprocess.run(args,cwd=root,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
                self.assertEqual(result.returncode,0,result.stdout)
                return result.stdout
            def configure(number):run('cmake','-S','.', '-B','build','-DBUILD_NUMBER='+str(number))
            def build():return run('cmake','--build','build','--config','Release','--parallel','2')
            def objects():return {p.relative_to(root):p.stat().st_mtime_ns for p in (root/'build').rglob('*') if p.suffix in ('.o','.obj')}
            configure(1); build(); before=objects(); self.assertEqual(len(before),2)
            manifest=root/'build/native-cache-inputs.json'
            cache.save(manifest,inputs)
            cache.pack(root/'cache.tar.gz',root,[root/'build'])
            shutil.rmtree(root/'build')
            for _,p in inputs:p.touch()
            cache.unpack(root/'cache.tar.gz',root,[root/'build'])
            cache.restore(manifest,inputs)
            configure(1); build(); self.assertEqual(objects(),before)
            # BSD Make compares whole seconds on macOS.
            time.sleep(1.05)
            configure(2); build(); changed=objects()
            self.assertEqual(sum(changed[p]!=before[p] for p in before),1)
            self.assertTrue(any('main.cpp' in str(p) and changed[p]!=before[p] for p in before))
            time.sleep(1.05)
            (root/'core.cpp').write_text('int value() { return 2; }\n')
            cache.restore(manifest,inputs);configure(2); build()
            self.assertTrue(any('core.cpp' in str(p) and objects()[p]!=changed[p] for p in changed))


if __name__ == '__main__': unittest.main()
