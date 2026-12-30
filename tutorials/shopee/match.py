"""Train product representations and measure retrieval on unseen product groups."""

import argparse
import hashlib
import json
import os
import random
import uuid
from pathlib import Path

import numpy as np
import pandas as pd
import torch
from PIL import Image, ImageFile
from pytorch_metric_learning import losses, samplers
from torch import nn
from torch.nn import functional as F
from torch.utils.data import DataLoader, TensorDataset
from tqdm import tqdm
from transformers import AutoModel, AutoTokenizer, CLIPProcessor, CLIPVisionModelWithProjection

from aster import Client, Document

TEXT_MODEL = "intfloat/multilingual-e5-small"
TEXT_REVISION = "614241f622f53c4eeff9890bdc4f31cfecc418b3"
IMAGE_MODEL = "openai/clip-vit-base-patch32"
IMAGE_REVISION = "3d74acf9a28c67741b2f4f2ea7635f0aaf6f0268"
SEED = 42
ImageFile.LOAD_TRUNCATED_IMAGES = True


def device():
    if torch.cuda.is_available():
        return "cuda"
    if torch.backends.mps.is_available():
        return "mps"
    return "cpu"


def read_data(path, dataset="train"):
    rows = pd.read_csv(path / f"{dataset}.csv").fillna({"title": ""})
    required = {"posting_id", "title", "image"}
    if dataset == "train":
        required.add("label_group")
    if not required.issubset(rows.columns) or rows.posting_id.duplicated().any():
        raise ValueError(f"{dataset}.csv is missing required columns or has duplicate posting IDs")
    return rows


def split_groups(rows):
    groups = np.array(sorted(rows.label_group.unique()))
    np.random.default_rng(SEED).shuffle(groups)
    a, b = int(len(groups) * 0.8), int(len(groups) * 0.9)
    return tuple(
        np.flatnonzero(rows.label_group.isin(part).to_numpy())
        for part in (groups[:a], groups[a:b], groups[b:])
    )


def gallery_queries(rows, indices):
    # One held-out listing per product with a known match. Singletons remain
    # in the gallery as distractors, but cannot be evaluated for top-1.
    rng = np.random.default_rng(SEED)
    gallery, queries = [], []
    for _, group in rows.iloc[indices].groupby("label_group", sort=True):
        members = group.index.to_numpy()
        if len(members) > 1:
            query = int(rng.choice(members))
            queries.append(query)
            gallery.extend(int(i) for i in members if i != query)
        else:
            gallery.extend(map(int, members))
    return np.array(gallery, dtype=int), np.array(queries, dtype=int)


@torch.inference_mode()
def extract(args, rows):
    target = device()
    print("embedding on", target, flush=True)
    tokenizer = AutoTokenizer.from_pretrained(TEXT_MODEL, revision=TEXT_REVISION)
    text_model = AutoModel.from_pretrained(TEXT_MODEL, revision=TEXT_REVISION).to(target).eval()
    processor = CLIPProcessor.from_pretrained(IMAGE_MODEL, revision=IMAGE_REVISION)
    image_model = (
        CLIPVisionModelWithProjection.from_pretrained(IMAGE_MODEL, revision=IMAGE_REVISION)
        .to(target)
        .eval()
    )
    texts, images = [], []
    for start in tqdm(range(0, len(rows), args.batch_size), desc="embedding"):
        batch = rows.iloc[start : start + args.batch_size]
        encoded = tokenizer(
            ["passage: " + s for s in batch.title.astype(str)],
            max_length=128,
            truncation=True,
            padding=True,
            return_tensors="pt",
        ).to(target)
        out = text_model(**encoded).last_hidden_state
        mask = encoded["attention_mask"].unsqueeze(-1)
        text = (out * mask).sum(dim=1) / mask.sum(dim=1).clamp(min=1)
        pictures = []
        for name in batch.image:
            with Image.open(args.data / f"{args.dataset}_images" / name) as picture:
                pictures.append(picture.convert("RGB"))
        pixels = processor(images=pictures, return_tensors="pt")["pixel_values"].to(target)
        image = image_model(pixel_values=pixels).image_embeds
        texts.append(F.normalize(text, dim=1).cpu().numpy())
        images.append(F.normalize(image, dim=1).cpu().numpy())
    digest = hashlib.sha256((args.data / f"{args.dataset}.csv").read_bytes()).hexdigest()
    np.savez_compressed(
        args.features, text=np.concatenate(texts), image=np.concatenate(images), csv_sha256=digest
    )
    print("saved", args.features)


class Projection(nn.Module):
    def __init__(self, dimension):
        super().__init__()
        self.linear = nn.Linear(dimension, dimension, bias=False)
        nn.init.eye_(self.linear.weight)

    def forward(self, x):
        return F.normalize(self.linear(x), dim=-1)


def load_features(args, rows):
    with np.load(args.features, allow_pickle=False) as data:
        digest = hashlib.sha256((args.data / f"{args.dataset}.csv").read_bytes()).hexdigest()
        if str(data["csv_sha256"]) != digest or len(data["text"]) != len(rows):
            raise ValueError("features do not match the CSV; run extract again")
        return data["text"], data["image"]


def train(args, rows, text, image):
    random.seed(SEED)
    np.random.seed(SEED)
    torch.manual_seed(SEED)
    indices, _, _ = split_groups(rows)
    train_rows = rows.iloc[indices]
    counts = train_rows.label_group.value_counts()
    indices = indices[train_rows.label_group.map(counts).to_numpy() >= 2]
    labels, _ = pd.factorize(rows.iloc[indices].label_group, sort=True)
    data = TensorDataset(
        torch.from_numpy(text[indices]), torch.from_numpy(image[indices]), torch.from_numpy(labels)
    )
    sampler = samplers.MPerClassSampler(
        labels, m=2, batch_size=args.batch_size, length_before_new_iter=len(indices)
    )
    loader = DataLoader(data, batch_size=args.batch_size, sampler=sampler, drop_last=True)
    target = device()
    heads = nn.ModuleDict(
        {"text": Projection(text.shape[1]), "image": Projection(image.shape[1])}
    ).to(target)
    loss_fn = losses.MultiSimilarityLoss()
    optimizer = torch.optim.AdamW(heads.parameters(), lr=args.lr, weight_decay=0)
    for epoch in range(args.epochs):
        total = 0.0
        for t, i, y in tqdm(loader, desc=f"epoch {epoch + 1}"):
            t, i, y = t.to(target), i.to(target), y.to(target)
            loss = loss_fn(heads["text"](t), y) + loss_fn(heads["image"](i), y)
            optimizer.zero_grad()
            loss.backward()
            optimizer.step()
            total += loss.item()
        print(f"epoch {epoch + 1}: loss {total / len(loader):.4f}", flush=True)
        torch.save(
            {"state": heads.cpu().state_dict(), "epoch": epoch + 1},
            args.output / f"epoch-{epoch + 1}.pt",
        )
        heads.to(target)


@torch.inference_mode()
def projected(text, image, checkpoint):
    heads = nn.ModuleDict({"text": Projection(text.shape[1]), "image": Projection(image.shape[1])})
    if checkpoint:
        heads.load_state_dict(
            torch.load(checkpoint, map_location="cpu", weights_only=True)["state"]
        )
    heads.eval()
    return (
        heads["text"](torch.from_numpy(text)).numpy(),
        heads["image"](torch.from_numpy(image)).numpy(),
    )


def create_index(rows, indices, text, image):
    client = (
        Client.builder()
        .url(os.environ.get("ASTER_URL", "http://127.0.0.1:8080"))
        .timeout(120)
        .build()
    )
    name = "shopee-" + uuid.uuid4().hex
    try:
        collection = (
            client.new_collection(name)
            .vector("title", dimension=text.shape[1], metric="cosine")
            .vector("image", dimension=image.shape[1], metric="cosine")
            .column("words", "text", search=True)
            .create()
        )
    except BaseException:
        client.close()
        raise
    try:
        for start in tqdm(range(0, len(indices), 100), desc="indexing"):
            documents = [
                (
                    Document.builder(str(rows.posting_id[i]))
                    .vector("title", text[i].tolist())
                    .vector("image", image[i].tolist())
                    .columns(words=str(rows.title[i])[:2000])
                    .build()
                )
                for i in indices[start : start + 100]
            ]
            collection.upsert_batch(documents)
    except BaseException:
        try:
            collection.drop()
        finally:
            client.close()
        raise
    return client, collection


def hybrid(query, words, args):
    return query.weights({"title": args.title_weight, "image": args.image_weight}).match(
        "words", words, weight=args.word_weight
    )


def evaluate(args, rows, text, image):
    _, valid, test = split_groups(rows)
    gallery, queries = gallery_queries(rows, valid if args.split == "valid" else test)
    if not len(queries):
        raise ValueError("no query groups with two or more listings")
    text, image = projected(text, image, args.checkpoint)
    client, collection = create_index(rows, gallery, text, image)
    try:
        label = dict(zip(rows.posting_id.astype(str), rows.label_group))
        correct = {"title": 0, "image": 0, "vectors": 0, "hybrid": 0}
        for i in tqdm(queries, desc=args.split):
            title = text[i].tolist()
            picture = image[i].tolist()
            searches = {
                "title": collection.query({"title": title}),
                "image": collection.query({"image": picture}),
                "vectors": collection.query({"title": title, "image": picture}).weights(
                    {"title": args.title_weight, "image": args.image_weight}
                ),
                "hybrid": hybrid(
                    collection.query({"title": title, "image": picture}),
                    str(rows.title[i])[:2000],
                    args,
                ),
            }
            for key, query in searches.items():
                hits = query.top_k(1).run()
                correct[key] += int(bool(hits) and label[hits[0].id] == rows.label_group[i])
        result = {
            "split": args.split,
            "queries": len(queries),
            "gallery": len(gallery),
            "checkpoint": str(args.checkpoint) if args.checkpoint else "pretrained",
            "weights": [args.title_weight, args.image_weight, args.word_weight],
            "top1": {k: v / len(queries) for k, v in correct.items()},
        }
        print(json.dumps(result, indent=2))
    finally:
        try:
            collection.drop()
        finally:
            client.close()


def matching(args, rows, text, image):
    text, image = projected(text, image, args.checkpoint)
    if args.command == "calibrate":
        _, indices, _ = split_groups(rows)
        groups = rows.iloc[indices].groupby("label_group").posting_id.agg(set).to_dict()
    else:
        indices = np.arange(len(rows))
    client, collection = create_index(rows, indices, text, image)
    try:
        thresholds = np.linspace(
            0, (args.title_weight + args.image_weight + args.word_weight) / 61, 201
        )
        totals = np.zeros(len(thresholds))
        submissions = []
        for i in tqdm(indices, desc=args.command):
            posting_id = str(rows.posting_id[i])
            hits = (
                hybrid(collection.like(posting_id), str(rows.title[i])[:2000], args)
                .top_k(args.max_matches - 1)
                .run()
            )
            if args.command == "calibrate":
                truth = groups[rows.label_group[i]]
                for n, threshold in enumerate(thresholds):
                    predicted = {posting_id} | {hit.id for hit in hits if hit.score >= threshold}
                    totals[n] += 2 * len(predicted & truth) / (len(predicted) + len(truth))
            else:
                predicted = [posting_id] + [hit.id for hit in hits if hit.score >= args.threshold]
                submissions.append((posting_id, " ".join(predicted)))
        if args.command == "calibrate":
            best = int(np.argmax(totals))
            print(
                json.dumps(
                    {
                        "split": "valid",
                        "queries": len(indices),
                        "max_matches": args.max_matches,
                        "threshold": float(thresholds[best]),
                        "weights": [args.title_weight, args.image_weight, args.word_weight],
                        "mean_f1": float(totals[best] / len(indices)),
                    },
                    indent=2,
                )
            )
        else:
            pd.DataFrame(submissions, columns=["posting_id", "matches"]).to_csv(
                args.submission, index=False
            )
            print("wrote", args.submission)
    finally:
        try:
            collection.drop()
        finally:
            client.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["extract", "train", "evaluate", "calibrate", "submit"])
    parser.add_argument("--data", type=Path, required=True)
    parser.add_argument("--features", type=Path, required=True)
    parser.add_argument("--dataset", choices=["train", "test"], default="train")
    parser.add_argument("--output", type=Path, default=Path("checkpoints"))
    parser.add_argument("--batch-size", type=int, default=64)
    parser.add_argument("--epochs", type=int, default=3)
    parser.add_argument("--lr", type=float, default=0.0001)
    parser.add_argument("--split", choices=["valid", "test"], default="valid")
    parser.add_argument("--checkpoint", type=Path)
    parser.add_argument("--threshold", type=float)
    parser.add_argument("--max-matches", type=int, default=50)
    parser.add_argument("--title-weight", type=float, default=1.0)
    parser.add_argument("--image-weight", type=float, default=1.0)
    parser.add_argument("--word-weight", type=float, default=1.0)
    parser.add_argument("--submission", type=Path, default=Path("submission.csv"))
    args = parser.parse_args()
    if args.batch_size < 2 or args.batch_size % 2:
        parser.error("--batch-size must be an even number of at least two")
    if not 2 <= args.max_matches <= 1000:
        parser.error("--max-matches must be between 2 and 1000")
    if min(args.title_weight, args.image_weight, args.word_weight) <= 0:
        parser.error("search weights must be positive")
    if args.command == "submit" and (args.dataset != "test" or args.threshold is None):
        parser.error("submit needs --dataset test and the validation --threshold")
    if args.command in ("train", "evaluate", "calibrate") and args.dataset != "train":
        parser.error(f"{args.command} needs --dataset train")
    rows = read_data(args.data, args.dataset)
    if args.command == "extract":
        extract(args, rows)
    else:
        text, image = load_features(args, rows)
        if args.command == "train":
            args.output.mkdir(parents=True, exist_ok=True)
            train(args, rows, text, image)
        elif args.command == "evaluate":
            evaluate(args, rows, text, image)
        else:
            matching(args, rows, text, image)


if __name__ == "__main__":
    main()
