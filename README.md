# read_dbc

Leitura **rápida** de arquivos `.dbc` do **DATASUS** (SUS) direto para um
`pandas.DataFrame`, em **uma única passada em C** — no mesmo espírito do pacote R
[`read.dbc`](https://github.com/danicat/read.dbc) (`foreign::read.dbf`).

Arquivos como `PAMS2609.DBC` (SIA-PA, Produção Ambulatorial) têm **>1 milhão de
linhas × 60+ colunas**. Ler isso com `dbfread`/`pd.DataFrame(...)` cria um objeto
string por célula (~5 GB) e estoura a RAM. Esta extensão:

1. lê o `.dbc` inteiro em memória;
2. descomprime com **blast/implode** (o mesmo algoritmo do TabWin/pyreaddbc) direto
   para RAM, **sem arquivo temporário**;
3. percorre os registros **uma vez**, deduplicando o texto com uma **tabela hash**
   (equivalente à internação de strings do R);
4. devolve as colunas como arrays numpy → pandas (`category` / `Int64` / `float64`).

## Instalação

Requer **Python 3.9+** e um **compilador C** (`gcc`/`clang`), além de `numpy`/`pandas`
(instalados automaticamente).

```bash
# direto do GitHub
pip install "git+https://github.com/daltonpinheiro/read_dbc.git"

# ou clonando e instalando
git clone https://github.com/SEU_USUARIO/read_dbc.git
cd read_dbc
pip install .
```

No Linux, se não houver compilador: `sudo apt install build-essential python3-dev`.

## Uso

```python
import read_dbc

df = read_dbc("PAMS2609.DBC")   # módulo chamável

# ou
from read_dbc import read_dbc
df = read_dbc("arquivo.dbc", encoding="latin-1")   # latin-1 é o padrão do DATASUS
```

Colunas de texto vêm como `category` (compacto); numéricas como `Int64`/`float64`.

```python
df.groupby("PA_SEXO")["PA_VALPRO"].sum()
df["PA_QTDPRO"].sum()
```

## Desempenho (PAMS2609: 1.264.489 × 62)

| Abordagem | Tempo |
|---|---|
| pandas puro (`np.unique` por coluna) | ~16 s |
| **read_dbc (C, uma passada)** | **~5 s** |

Os números são **idênticos** aos do pandas (`strtod`, arredondamento correto).

## Créditos

O descompressor `blast.c`/`blast.h` é de
[Mark Adler](https://github.com/madler/zlib/tree/master/contrib/blast) (zlib), também
usado pelo projeto `pyreaddbc`/`PySUS`. O formato `.dbc` é do Ministério da Saúde
(DATASUS); este projeto não tem vínculo com o governo.
