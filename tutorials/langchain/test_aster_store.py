"""LangChain's own tests for vector stores."""

import os
import uuid

import pytest
from aster import Client
from langchain_tests.integration_tests import VectorStoreIntegrationTests

from aster_store import AsterVectorStore


class TestAsterVectorStore(VectorStoreIntegrationTests):
    @pytest.fixture()
    def vectorstore(self):
        client = Client.builder().url(os.environ.get("ASTER_URL", "http://127.0.0.1:8080")).build()
        name = f"test-{uuid.uuid4().hex}"
        yield AsterVectorStore(client, name, self.get_embeddings())
        client.collection(name).drop()
