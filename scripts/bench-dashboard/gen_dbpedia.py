#!/usr/bin/env python3
"""Generate dbpedia-openai-500k-angular.hdf5 the way ann-benchmarks does:
first 500k rows of KShivendu/dbpedia-entities-openai-1M, last 10k as test,
cosine (angular) 10-NN ground truth. Output matches ann-benchmarks HDF5 format
(train / test / neighbors / distances) so recall is comparable to Mark's runs."""
import os, sys, json, urllib.request, numpy as np, h5py
import pyarrow.parquet as pq

REPO = "KShivendu/dbpedia-entities-openai-1M"
OUT = _os.environ.get("DBPEDIA_OUT", "/tmp/dbpedia.hdf5")
CACHE = _os.environ.get("DBPEDIA_CACHE", "/tmp/dbpedia_parquet")
import os as _os
N_TOTAL = int(_os.environ.get("DBPEDIA_N", "200000")); N_TEST, K = 10_000, 100   # ann-benchmarks keeps 100 neighbors
os.makedirs(CACHE, exist_ok=True)

# 1) file list
meta = json.load(urllib.request.urlopen(f"https://huggingface.co/api/datasets/{REPO}"))
files = sorted(f["rfilename"] for f in meta["siblings"]
               if f["rfilename"].startswith("data/") and f["rfilename"].endswith(".parquet"))
print(f"{len(files)} parquet files; downloading until we have {N_TOTAL} rows", flush=True)

# 2) download + read until we have N_TOTAL embeddings
chunks, have = [], 0
for rf in files:
    if have >= N_TOTAL: break
    local = os.path.join(CACHE, os.path.basename(rf))
    if not os.path.exists(local):
        url = f"https://huggingface.co/datasets/{REPO}/resolve/main/{rf}"
        print("  download", os.path.basename(rf), flush=True)
        urllib.request.urlretrieve(url, local + ".tmp"); os.rename(local + ".tmp", local)
    t = pq.read_table(local, columns=["openai"])
    arr = np.asarray(t.column("openai").to_pylist(), dtype=np.float32)
    chunks.append(arr); have += len(arr)
    print(f"  have {have} rows", flush=True)

emb = np.concatenate(chunks, axis=0)[:N_TOTAL]
print("embeddings", emb.shape, flush=True)
train, test = emb[:-N_TEST], emb[-N_TEST:]
print("train", train.shape, "test", test.shape, flush=True)

# 3) cosine (angular) ground truth: normalize, top-K by dot product
def norm(a):
    n = np.linalg.norm(a, axis=1, keepdims=True); n[n == 0] = 1; return a / n
trn, tsn = norm(train.astype(np.float32)), norm(test.astype(np.float32))
neighbors = np.zeros((N_TEST, K), dtype=np.int32)
distances = np.zeros((N_TEST, K), dtype=np.float32)
B = 500
for i in range(0, N_TEST, B):
    sims = tsn[i:i+B] @ trn.T              # (B, Ntrain) cosine similarity
    idx = np.argpartition(-sims, K, axis=1)[:, :K]
    part = np.take_along_axis(sims, idx, axis=1)
    order = np.argsort(-part, axis=1)
    nb = np.take_along_axis(idx, order, axis=1)
    neighbors[i:i+B] = nb
    distances[i:i+B] = 1.0 - np.take_along_axis(sims, nb, axis=1)   # angular distance
    print(f"  GT {i+B}/{N_TEST}", flush=True)

# 4) write ann-benchmarks HDF5
with h5py.File(OUT + ".tmp", "w") as f:
    f.attrs["distance"] = "angular"; f.attrs["dimension"] = train.shape[1]
    f.create_dataset("train", data=train)
    f.create_dataset("test", data=test)
    f.create_dataset("neighbors", data=neighbors)
    f.create_dataset("distances", data=distances)
os.rename(OUT + ".tmp", OUT)
print("WROTE", OUT, os.path.getsize(OUT) // (1024*1024), "MB", flush=True)
