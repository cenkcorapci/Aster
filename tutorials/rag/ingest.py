"""Split Markdown files into passages and store them: python ingest.py DIRECTORY"""

import re
import sys
from pathlib import Path

from store import create_passages, embedder

from aster import Document

MAX_CHARS = 1200


def passages(text):
    """(heading, passage) pairs: paragraphs of one section, up to MAX_CHARS."""
    for section in re.split(r"^(?=#{1,3} )", text, flags=re.M):
        heading = re.match(r"#+ (.*)", section)
        title = heading[1].strip() if heading else ""
        passage = lead = ""
        for paragraph in section.split("\n\n"):
            # A paragraph that is too long by itself is cut.
            for part in re.findall(rf"[\s\S]{{1,{MAX_CHARS}}}", paragraph):
                if passage and len(passage) + len(part) > MAX_CHARS:
                    yield title, passage.strip()
                    passage = lead  # a list keeps the sentence that announces it
                passage += part + "\n\n"
                lead = part + "\n\n" if part.rstrip().endswith(":") else ""
        if passage.strip() and passage.strip() != section.split("\n")[0]:
            yield title, passage.strip()


def main(directory):
    rows = []
    for path in sorted(Path(directory).rglob("*.md")):
        source = str(path.relative_to(directory))
        for n, (title, text) in enumerate(passages(path.read_text())):
            rows.append((f"{source}#{n}".replace("/", ":"), source, title[:256], text))

    store = create_passages()
    # The title says what a passage is about, so it is embedded with it.
    vectors = embedder.embed([f"{title}\n{text}" for _, _, title, text in rows])
    documents = [
        Document.builder(id).vector(vector).columns(source=source, title=title, text=text).build()
        for (id, source, title, text), vector in zip(rows, vectors)
    ]
    for i in range(0, len(documents), 500):
        store.upsert_batch(documents[i : i + 500])
    print(f"{len(documents)} passages")


if __name__ == "__main__":
    main(sys.argv[1])
