from setuptools import Extension, setup
import sys


def build_extension():
    if sys.platform == "win32":
        compile_args = ["/O2", "/GL"]
        link_args = ["/LTCG", "/MANIFEST:NO"]
    else:
        compile_args = ["-O3", "-march=native"]
        link_args = []

    return Extension(
        "apex_core",
        sources=["apex_core.c"],
        extra_compile_args=compile_args,
        extra_link_args=link_args,
    )


setup(
    name="apex_core",
    version="0.1.0",
    ext_modules=[build_extension()],
)
