# Tutorials

The code of the posts on [asterdb.dev/blog](https://asterdb.dev/blog). Each folder runs on its own.

| Folder | Shows | Needs |
| --- | --- | --- |
| [local-setup](local-setup) | Run Aster on your machine and check that it keeps your data | Docker, Python 3.9 |
| [ann-cpp](ann-cpp) | Approximate search in C++, with recall and latency measured | C++20, CMake |
| [fastembed](fastembed) | Embeddings on the CPU; dense, sparse and hybrid search | Python 3.11 |
| [langchain](langchain) | Aster as a LangChain vector store | Python 3.11 |
| [rag](rag) | Answers from your documents with vLLM and Llama 3.1 | Python 3.11, a GPU or a Mac with Apple silicon |
| [shopee](shopee) | Product matching with title and image metric learning | Python 3.11, a GPU, Shopee competition data |

All of them expect Aster 1.9.0 or newer at `http://127.0.0.1:8080`; set `ASTER_URL` for another
address. [local-setup](local-setup) starts one.

`./tutorials/test.sh` runs the small tutorials against a server binary; `./tutorials/test.sh all`
includes rag, which needs vLLM at `VLLM_URL`. Shopee has its own tests and needs its
competition data for the full experiment.
