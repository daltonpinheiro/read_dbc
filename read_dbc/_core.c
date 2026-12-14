/* _core.c — leitura de arquivos .dbc do DATASUS em uma única passada (C).

   Pipeline:
     1. lê o .dbc inteiro em memória;
     2. descomprime (blast/implode) direto para um buffer em RAM (sem arquivo);
     3. percorre os registros UMA vez, extraindo cada campo para a sua coluna e
        deduplicando os campos de texto com uma tabela hash (equivalente à
        internação de strings do R);
     4. devolve (nomes, tipos, colunas) para o Python montar o DataFrame.
*/
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#define NPY_NO_DEPRECATED_API NPY_1_7_API_VERSION
#include <numpy/arrayobject.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "blast.h"

/* ---------- leitura little-endian ---------- */
static inline uint16_t rd16(const unsigned char *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}
static inline uint32_t rd32(const unsigned char *p) {
    return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24));
}

/* ---------- entrada/saída em memória para o blast ---------- */
typedef struct { const unsigned char *data; size_t len; size_t pos; } Min;
static unsigned Min_in(void *how, unsigned char **buf) {
    Min *m = (Min *)how;
    if (m->pos >= m->len) return 0;
    *buf = (unsigned char *)(m->data + m->pos);
    size_t avail = m->len - m->pos;
    m->pos = m->len;                 /* entrega tudo de uma vez */
    return (unsigned)avail;
}

typedef struct { unsigned char *data; size_t cap; size_t len; } Mout;
static int Mout_out(void *how, unsigned char *buf, unsigned len) {
    Mout *m = (Mout *)how;
    if (m->len + len > m->cap) return 1;
    memcpy(m->data + m->len, buf, len);
    m->len += len;
    return 0;
}

/* ---------- descritor de campo ---------- */
typedef struct { char name[12]; char type; int width; int decimals; } Field;

/* ---------- tabela hash para deduplicação ---------- */
typedef struct {
    uint32_t *table;
    size_t size;        /* potência de 2 */
    size_t nuniq;
    char **uniq;
    size_t cap;
} Dedup;

static uint32_t hash_bytes(const char *s, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return h;
}

static int dedup_init(Dedup *d) {
    d->size = 64;
    d->nuniq = 0;
    d->cap = 0;
    d->uniq = NULL;
    d->table = (uint32_t *)calloc(d->size, sizeof(uint32_t));
    return d->table ? 0 : -1;
}

static int dedup_grow(Dedup *d) {
    size_t newsize = d->size * 2;
    uint32_t *nt = (uint32_t *)calloc(newsize, sizeof(uint32_t));
    if (!nt) return -1;
    for (size_t i = 0; i < d->size; i++) {
        uint32_t entry = d->table[i];
        if (entry == 0) continue;
        size_t uidx = entry - 1;
        size_t len = strlen(d->uniq[uidx]);
        uint32_t h = hash_bytes(d->uniq[uidx], len);
        size_t j = h & (newsize - 1);
        while (nt[j] != 0) j = (j + 1) & (newsize - 1);
        nt[j] = entry;
    }
    free(d->table);
    d->table = nt;
    d->size = newsize;
    return 0;
}

static int dedup_add(Dedup *d, const unsigned char *raw, int width) {
    uint32_t h = hash_bytes((const char *)raw, (size_t)width);
    size_t mask = d->size - 1;
    size_t i = h & mask;
    while (d->table[i] != 0) {
        uint32_t uidx = d->table[i] - 1;
        if (memcmp(d->uniq[uidx], raw, (size_t)width) == 0)
            return (int)uidx;
        i = (i + 1) & mask;
    }
    if (d->nuniq == d->cap) {
        size_t nc = d->cap ? d->cap * 2 : 64;
        char **nu = (char **)realloc(d->uniq, nc * sizeof(char *));
        if (!nu) return -1;
        d->uniq = nu;
        d->cap = nc;
    }
    char *copy = (char *)malloc((size_t)width + 1);
    if (!copy) return -1;
    memcpy(copy, raw, (size_t)width);
    copy[width] = 0;
    d->uniq[d->nuniq] = copy;
    d->table[i] = (uint32_t)(d->nuniq + 1);
    int code = (int)d->nuniq;
    d->nuniq++;
    if (d->nuniq * 10 >= d->size * 7) {   /* fator de carga > 0.7 -> cresce */
        if (dedup_grow(d) != 0) return -1;
    }
    return code;
}

static void dedup_free(Dedup *d) {
    for (size_t i = 0; i < d->nuniq; i++) free(d->uniq[i]);
    free(d->uniq);
    free(d->table);
}

/* ---------- helpers ---------- */
static double parse_num(const unsigned char *src, int width) {
    if (memchr(src, '*', (size_t)width)) return NAN;   /* marcador de estouro */
    char buf[64];
    memcpy(buf, src, (size_t)width);
    buf[width] = 0;
    char *end = NULL;
    double v = strtod(buf, &end);   /* strtod pula espaços iniciais e é correto */
    if (end == buf) return NAN;     /* nada foi convertido (campo vazio) */
    return v;
}

/* ---------- construção de numpy arrays ---------- */
static PyObject *make_float_array(const double *data, npy_intp n) {
    PyObject *arr = PyArray_SimpleNew(1, &n, NPY_FLOAT64);
    if (!arr) return NULL;
    memcpy(PyArray_DATA((PyArrayObject *)arr), data, (size_t)n * sizeof(double));
    return arr;
}

static PyObject *make_codes_array(const int32_t *codes, npy_intp n, size_t nuniq) {
    int typenum;
    if (nuniq <= 127) typenum = NPY_INT8;
    else if (nuniq <= 32767) typenum = NPY_INT16;
    else typenum = NPY_INT32;
    PyObject *arr = PyArray_SimpleNew(1, &n, typenum);
    if (!arr) return NULL;
    void *dst = PyArray_DATA((PyArrayObject *)arr);
    for (npy_intp i = 0; i < n; i++) {
        if (typenum == NPY_INT8) ((int8_t *)dst)[i] = (int8_t)codes[i];
        else if (typenum == NPY_INT16) ((int16_t *)dst)[i] = (int16_t)codes[i];
        else ((int32_t *)dst)[i] = codes[i];
    }
    return arr;
}

static PyObject *make_unique_list(Dedup *d, const char *encoding) {
    PyObject *list = PyList_New((Py_ssize_t)d->nuniq);
    if (!list) return NULL;
    for (size_t i = 0; i < d->nuniq; i++) {
        const char *s = d->uniq[i];
        size_t len = strlen(s);
        while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\0')) len--;
        PyObject *obj = PyUnicode_Decode(s, (Py_ssize_t)len, encoding, "replace");
        if (!obj) { Py_DECREF(list); return NULL; }
        PyList_SET_ITEM(list, (Py_ssize_t)i, obj);
    }
    return list;
}

/* ---------- função principal ---------- */
static PyObject *py_read_dbc(PyObject *self, PyObject *args) {
    const char *path;
    const char *encoding = "latin-1";
    if (!PyArg_ParseTuple(args, "s|s", &path, &encoding)) return NULL;

    FILE *f = fopen(path, "rb");
    if (!f) { PyErr_SetFromErrnoWithFilename(PyExc_OSError, path); return NULL; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 16) {
        fclose(f);
        PyErr_SetString(PyExc_ValueError, "arquivo .dbc muito pequeno");
        return NULL;
    }
    unsigned char *dbc = (unsigned char *)malloc((size_t)fsz);
    if (!dbc) { fclose(f); PyErr_NoMemory(); return NULL; }
    if (fread(dbc, 1, (size_t)fsz, f) != (size_t)fsz) {
        fclose(f); free(dbc);
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }
    fclose(f);

    uint32_t nrecords = rd32(dbc + 4);
    uint16_t header_size = rd16(dbc + 8);
    uint16_t record_size = rd16(dbc + 10);
    if ((size_t)header_size + 4 > (size_t)fsz) {
        free(dbc);
        PyErr_SetString(PyExc_ValueError, "cabeçalho .dbc inválido");
        return NULL;
    }

    /* descomprime direto para RAM (o +1 é o marcador 0x1A de fim de DBF) */
    size_t data_cap = (size_t)nrecords * record_size + 1;
    size_t out_size = (size_t)header_size + data_cap;
    unsigned char *dbf = (unsigned char *)malloc(out_size);
    if (!dbf) { free(dbc); PyErr_NoMemory(); return NULL; }
    memcpy(dbf, dbc, header_size);

    Min min = { dbc + header_size + 4, (size_t)fsz - header_size - 4, 0 };
    Mout mout = { dbf + header_size, data_cap, 0 };
    int ret = blast(Min_in, &min, Mout_out, &mout);
    free(dbc);
    if (ret != 0) {
        free(dbf);
        PyErr_SetString(PyExc_RuntimeError, "erro ao descomprimir o arquivo .dbc");
        return NULL;
    }

    /* parseia os descritores de campo */
    Field *fields = (Field *)calloc(2048, sizeof(Field));
    if (!fields) { free(dbf); PyErr_NoMemory(); return NULL; }
    int nfields = 0;
    for (int i = 32; i + 32 <= (int)header_size && nfields < 2048; i += 32) {
        if (dbf[i] == 0x0D) break;
        Field *fd = &fields[nfields];
        int nl = 0;
        while (nl < 11 && dbf[i + nl] != 0) { fd->name[nl] = (char)dbf[i + nl]; nl++; }
        fd->name[nl] = 0;
        fd->type = (char)dbf[i + 11];
        fd->width = dbf[i + 16];
        fd->decimals = dbf[i + 17];
        nfields++;
    }

    /* aloca armazenamento por coluna */
    double **num = (double **)calloc((size_t)nfields, sizeof(double *));
    int32_t **codes = (int32_t **)calloc((size_t)nfields, sizeof(int32_t *));
    Dedup *ded = (Dedup *)calloc((size_t)nfields, sizeof(Dedup));
    if (!num || !codes || !ded) {
        free(dbf); free(fields); free(num); free(codes); free(ded);
        PyErr_NoMemory(); return NULL;
    }
    int alloc_err = 0;
    for (int k = 0; k < nfields; k++) {
        char t = fields[k].type;
        if (t == 'N' || t == 'F') {
            num[k] = (double *)malloc((size_t)nrecords * sizeof(double));
            if (!num[k]) alloc_err = 1;
        } else {
            codes[k] = (int32_t *)malloc((size_t)nrecords * sizeof(int32_t));
            if (!codes[k]) alloc_err = 1;
            else if (dedup_init(&ded[k]) != 0) alloc_err = 1;
        }
        if (alloc_err) break;
    }
    if (alloc_err) {
        for (int k = 0; k < nfields; k++) { free(num[k]); free(codes[k]); dedup_free(&ded[k]); }
        free(num); free(codes); free(ded); free(fields); free(dbf);
        PyErr_NoMemory(); return NULL;
    }

    /* passada única sobre os registros */
    const unsigned char *rec0 = dbf + header_size;
    int64_t nactive = 0;
    for (uint32_t r = 0; r < nrecords; r++) {
        const unsigned char *p = rec0 + (size_t)r * record_size;
        if (p[0] == 0x2A) continue;   /* registro apagado */
        int off = 1;
        for (int k = 0; k < nfields; k++) {
            const unsigned char *src = p + off;
            if (fields[k].type == 'N' || fields[k].type == 'F') {
                num[k][nactive] = parse_num(src, fields[k].width);
            } else {
                int c = dedup_add(&ded[k], src, fields[k].width);
                if (c < 0) {
                    free(dbf);
                    for (int q = 0; q < nfields; q++) { free(num[q]); free(codes[q]); dedup_free(&ded[q]); }
                    free(num); free(codes); free(ded); free(fields);
                    PyErr_NoMemory(); return NULL;
                }
                codes[k][nactive] = c;
            }
            off += fields[k].width;
        }
        nactive++;
    }
    free(dbf);
    dbf = NULL;

    /* constrói o retorno: (names, types, columns) */
    PyObject *names = PyList_New(nfields);
    PyObject *types = PyList_New(nfields);
    PyObject *columns = PyList_New(nfields);
    if (!names || !types || !columns) {
        Py_XDECREF(names); Py_XDECREF(types); Py_XDECREF(columns);
        for (int q = 0; q < nfields; q++) { free(num[q]); free(codes[q]); dedup_free(&ded[q]); }
        free(num); free(codes); free(ded); free(fields);
        PyErr_NoMemory(); return NULL;
    }

    for (int k = 0; k < nfields; k++) {
        PyObject *nm = PyUnicode_FromString(fields[k].name);
        if (!nm) goto fail;
        PyList_SET_ITEM(names, k, nm);

        if (fields[k].type == 'N' || fields[k].type == 'F') {
            const char *ty = fields[k].decimals == 0 ? "I" : "N";
            PyObject *ty_obj = PyUnicode_FromString(ty);
            if (!ty_obj) goto fail;
            PyList_SET_ITEM(types, k, ty_obj);
            PyObject *arr = make_float_array(num[k], (npy_intp)nactive);
            if (!arr) goto fail;
            PyList_SET_ITEM(columns, k, arr);
        } else {
            PyObject *ty_obj = PyUnicode_FromString("C");
            if (!ty_obj) goto fail;
            PyList_SET_ITEM(types, k, ty_obj);
            PyObject *arr = make_codes_array(codes[k], (npy_intp)nactive, ded[k].nuniq);
            if (!arr) goto fail;
            PyObject *uniq = make_unique_list(&ded[k], encoding);
            if (!uniq) { Py_DECREF(arr); goto fail; }
            PyObject *tup = PyTuple_New(2);
            if (!tup) { Py_DECREF(arr); Py_DECREF(uniq); goto fail; }
            PyTuple_SET_ITEM(tup, 0, arr);
            PyTuple_SET_ITEM(tup, 1, uniq);
            PyList_SET_ITEM(columns, k, tup);
        }

        /* libera o temporário desta coluna já convertido */
        free(num[k]); num[k] = NULL;
        free(codes[k]); codes[k] = NULL;
        dedup_free(&ded[k]);
    }
    free(num); free(codes); free(ded); free(fields);

    PyObject *result = PyTuple_New(3);
    PyTuple_SET_ITEM(result, 0, names);
    PyTuple_SET_ITEM(result, 1, types);
    PyTuple_SET_ITEM(result, 2, columns);
    return result;

fail:
    Py_DECREF(names);
    Py_DECREF(types);
    Py_DECREF(columns);
    for (int q = 0; q < nfields; q++) { free(num[q]); free(codes[q]); dedup_free(&ded[q]); }
    free(num); free(codes); free(ded); free(fields);
    return NULL;
}

static PyMethodDef methods[] = {
    {"read_dbc", py_read_dbc, METH_VARARGS,
     "Lê um arquivo .dbc (DATASUS) e devolve (names, types, columns)."},
    {NULL, NULL, 0, NULL}
};

static struct PyModuleDef moduledef = {
    PyModuleDef_HEAD_INIT, "_core", NULL, -1, methods
};

PyMODINIT_FUNC PyInit__core(void) {
    import_array();
    return PyModule_Create(&moduledef);
}
