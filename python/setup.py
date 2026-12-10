# Builds the C library into the package as pbitmap/_libpbitmap*.so, loaded with ctypes.
import os

from setuptools import Extension, setup
from setuptools.command.build_ext import build_ext

here = os.path.dirname(os.path.abspath(__file__))
src = os.path.relpath(os.path.join(here, "..", "src", "pbitmap.c"), here)
include = os.path.relpath(os.path.join(here, "..", "include"), here)


class BuildSharedLibrary(build_ext):
    # The library has no Python module init function; it is loaded with ctypes.
    def get_export_symbols(self, ext):
        return []


setup(
    ext_modules=[
        Extension(
            "pbitmap._libpbitmap",
            sources=[src],
            include_dirs=[include],
            extra_compile_args=["-O3", "-std=gnu11"],
            libraries=["pthread"],
        )
    ],
    cmdclass={"build_ext": BuildSharedLibrary},
)
