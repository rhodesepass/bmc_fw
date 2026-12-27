from hashlib import sha256
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


MAIN = Path(__file__).resolve().parents[1] / "main"
PROJECT = """cmake_minimum_required(VERSION 3.20)
project(images NONE)
set(COMPONENT_LIB images)
add_library(images INTERFACE)
function(idf_component_register)
endfunction()
function(idf_build_get_property out key)
endfunction()
function(target_compile_definitions target scope)
    foreach(definition IN LISTS ARGN)
        if(definition STREQUAL "EPASS_UNIFIED_SPL=1")
            file(WRITE "${CMAKE_BINARY_DIR}/unified" "${definition}")
        endif()
        if(definition MATCHES "^EPASS_SRGN_VERSION=")
            file(WRITE "${CMAKE_BINARY_DIR}/version" "${definition}")
        endif()
    endforeach()
endfunction()
function(target_add_binary_data target image mode rename name)
    file(WRITE "${CMAKE_BINARY_DIR}/${name}" "${image}")
endfunction()
include("${CMAKE_SOURCE_DIR}/main/CMakeLists.txt")
file(WRITE "${CMAKE_BINARY_DIR}/sources" "${uopbridge_source}|${boot_common}|${d1s_cross}")
"""


@unittest.skipUnless(shutil.which("cmake") and shutil.which("make"), "host CMake and make required")
class ImagePathsTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.output = self.root / "buildroot-next/output"
        self.images = self.output / "images"
        self.normal = self.images / "srgnboot.bin"
        self.rescue = self.images / "uopbridge/d1s-recovery-spl.bin"
        self.rescue.parent.mkdir(parents=True)
        self.normal.write_bytes(b"first")
        self.rescue.touch()
        (self.images / "ch32-touch.bin").touch()

    def configure(self, layout, *options, error=None):
        source = self.root / layout / "bmc_fw"
        build = source / "build"
        (source / "main").mkdir(parents=True, exist_ok=True)
        for name in ("CMakeLists.txt", "recovery.cmake"):
            shutil.copyfile(MAIN / name, source / "main" / name)
        (source / "CMakeLists.txt").write_text(PROJECT)
        result = subprocess.run(["cmake", "-G", "Unix Makefiles", "-S", source, "-B", build,
                                 *options], capture_output=True, text=True, timeout=15)
        if error:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
        return build

    def test_workspace_layouts(self):
        # An older output directory next to packages/bmc_fw must not win.
        stale = self.root / "packages/buildroot-next/output/images"
        (stale / "uopbridge").mkdir(parents=True)
        (stale / self.normal.name).touch()
        (stale / "uopbridge" / self.rescue.name).touch()
        for layout in ("packages", "worktrees", "."):
            with self.subTest(layout=layout):
                build = self.configure(layout)
                self.assertEqual((build / "falcon_spl").read_text(), str(self.normal))
                self.assertEqual((build / "fr4").read_text(), str(self.images / "ch32-touch.bin"))
                self.assertEqual((build / "d1s_recovery_spl").read_text(), str(self.rescue))

    def test_missing_and_explicit_images(self):
        other = self.root / "other.bin"
        other.touch()
        self.rescue.unlink()
        self.configure("packages", error="EPASS_UOPBRIDGE_IMAGE")
        self.normal.unlink()
        rescue = f"-DEPASS_UOPBRIDGE_IMAGE={other}"
        self.configure("packages", rescue, error="EPASS_SRGNBOOT_IMAGE")
        (self.root / "ch32-touch.bin").touch()
        build = self.configure("packages", rescue, f"-DEPASS_SRGNBOOT_IMAGE={other}")
        for name in ("falcon_spl", "d1s_recovery_spl"):
            self.assertEqual((build / name).read_text(), str(other))

    def test_unified_spl(self):
        self.rescue.unlink()
        self.normal.write_bytes(bytes(48) + b"SC8S" + bytes(12))
        self.configure("packages", error="SC8S srgnboot")
        self.normal.write_bytes(self.normal.read_bytes() + b"RVB1")
        build = self.configure("packages", f"-DEPASS_UOPBRIDGE_IMAGE={self.rescue}")
        self.assertTrue((build / "unified").exists())
        self.assertFalse((build / "d1s_recovery_spl").exists())
        self.assertEqual((build / "falcon_spl").read_text(), str(self.normal))

    def test_recovery_source_and_toolchain(self):
        packages = self.root / "packages"
        bridge = packages / "uopbridge"
        common = packages / "srgnboot/boot-common"
        compiler = self.output / "host/bin/riscv64-linux-gcc"
        for path in (bridge / "recovery/make_image.py", common / "recovery/dram.c", compiler):
            path.parent.mkdir(parents=True)
            path.touch()
        expected = f"{bridge}|{common}|{str(compiler)[:-3]}"
        build = self.configure("worktrees", f"-DEPASS_UOPBRIDGE_SOURCE={bridge}")
        self.assertEqual((build / "sources").read_text(), expected)
        self.rescue.unlink()
        build = self.configure("packages")
        self.assertEqual((build / "sources").read_text(), expected)

    def test_incremental_image_version(self):
        build = self.configure("packages")
        for data in (b"first", b"other", b"first"):
            self.normal.write_bytes(data)
            subprocess.run(["cmake", "--build", build, "--parallel", "4"],
                           check=True, capture_output=True, timeout=15)
            digest = sha256(data).hexdigest()[:16]
            self.assertIn(digest, (build / "version").read_text())
