"""Answer a question from the stored passages: python ask.py "QUESTION" """

import os
import sys
import time

from openai import OpenAI

from store import find

SYSTEM = """You answer questions from the passages below and from nothing else.
Give the number of the passage after each claim, like [2].
If the passages do not have the answer, say: "The documents do not say."
"""

llm = OpenAI(base_url=os.environ.get("VLLM_URL", "http://127.0.0.1:8000") + "/v1", api_key="none")


def ask(question):
    start = time.perf_counter()
    hits = find(question)
    found = time.perf_counter()
    context = "\n\n".join(
        f"[{n}] {hit.columns['source']}, {hit.columns['title']}\n{hit.columns['text']}"
        for n, hit in enumerate(hits, 1)
    )
    answer = llm.chat.completions.create(
        model=llm.models.list().data[0].id,
        messages=[
            {"role": "system", "content": SYSTEM},
            {"role": "user", "content": f"{context}\n\nQuestion: {question}"},
        ],
        temperature=0,
        max_tokens=400,
    )
    done = time.perf_counter()
    print(answer.choices[0].message.content.strip())
    print()
    for n, hit in enumerate(hits, 1):
        print(f"[{n}] {hit.columns['source']}, {hit.columns['title']}")
    print(f"\nsearch {1000 * (found - start):.0f} ms, answer {done - found:.1f} s")


if __name__ == "__main__":
    ask(sys.argv[1])
