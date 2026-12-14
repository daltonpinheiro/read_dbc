"""Leitura de arquivos .dbc do DATASUS via extensão C (passada única).

Uso:
    import read_dbc
    df = read_dbc("arquivo.dbc")

ou

    from read_dbc import read_dbc
    df = read_dbc("arquivo.dbc", encoding="latin-1")
"""
import sys
from types import ModuleType

from ._core import read_dbc as _read_dbc


def read_dbc(caminho, encoding="latin-1"):
    """Lê um arquivo .dbc (DATASUS) e devolve um pandas.DataFrame.

    - `caminho`: caminho do arquivo .dbc
    - `encoding`: codificação (DATASUS usa "latin-1"; nunca use "utf-8")

    As colunas de texto vêm como `category` (compacto) e as numéricas como
    `Int64`/`float64`.
    """
    import pandas as pd

    names, types, columns = _read_dbc(str(caminho), encoding)
    cols = {}
    for name, typ, col in zip(names, types, columns):
        if typ in ("I", "N"):
            cols[name] = pd.Series(col, dtype="Int64" if typ == "I" else "float64")
        else:
            codes, uniques = col
            cols[name] = pd.Categorical.from_codes(codes, categories=uniques)
    return pd.DataFrame(cols)


# Torna o módulo chamável: `import read_dbc; read_dbc("arquivo.dbc")`.
class _Callable(ModuleType):
    def __call__(self, *args, **kwargs):
        return read_dbc(*args, **kwargs)


sys.modules[__name__].__class__ = _Callable
