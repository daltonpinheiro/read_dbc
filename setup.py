"""Build do pacote read_dbc (extensão C)."""
from setuptools import Extension, setup

import numpy

setup(
    packages=["read_dbc"],
    install_requires=["pandas", "numpy"],
    ext_modules=[
        Extension(
            "read_dbc._core",
            sources=["read_dbc/_core.c", "read_dbc/blast.c"],
            include_dirs=[numpy.get_include()],
            extra_compile_args=["-O3"],
        )
    ],
)
