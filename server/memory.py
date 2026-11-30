import sqlite3
import threading
import logging
import chromadb
import ollama
from datetime import datetime
from pathlib import Path

log = logging.getLogger("miibo.memory")

_BASE = Path(__file__).parent
DB_PATH     = str(_BASE / "miibo.db")
CHROMA_PATH = str(_BASE / "chroma")
EMBED_MODEL = "nomic-embed-text"

_db_lock = threading.Lock()


def init_db():
    con = sqlite3.connect(DB_PATH, check_same_thread=False)
    con.executescript("""
        CREATE TABLE IF NOT EXISTS sessions (
            id         INTEGER PRIMARY KEY AUTOINCREMENT,
            started_at DATETIME DEFAULT CURRENT_TIMESTAMP
        );
        CREATE TABLE IF NOT EXISTS messages (
            id         INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id INTEGER NOT NULL,
            role       TEXT NOT NULL,
            content    TEXT NOT NULL,
            created_at DATETIME DEFAULT CURRENT_TIMESTAMP
        );
        CREATE TABLE IF NOT EXISTS user_profile (
            key        TEXT PRIMARY KEY,
            value      TEXT NOT NULL,
            updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
        );
    """)
    con.commit()
    return con


_chroma     = chromadb.PersistentClient(path=CHROMA_PATH)
_collection = _chroma.get_or_create_collection("conversations")


def _embed(text: str) -> list:
    return ollama.embeddings(model=EMBED_MODEL, prompt=text, keep_alive=-1)["embedding"]


def new_session(con) -> int:
    with _db_lock:
        cur = con.execute("INSERT INTO sessions DEFAULT VALUES")
        con.commit()
        return cur.lastrowid


def save_message(con, session_id: int, role: str, content: str):
    with _db_lock:
        con.execute(
            "INSERT INTO messages (session_id, role, content) VALUES (?,?,?)",
            (session_id, role, content),
        )
        con.commit()
    try:
        doc_id = f"{session_id}_{role}_{datetime.now().timestamp()}"
        _collection.add(
            ids=[doc_id],
            embeddings=[_embed(content)],
            documents=[content],
            metadatas=[{"role": role, "session_id": str(session_id)}],
        )
    except Exception as e:
        log.warning(f"ChromaDB save skipped: {e}")


def get_recent(con, session_id: int, n: int = 8) -> list:
    with _db_lock:
        rows = con.execute(
            "SELECT role, content FROM messages "
            "WHERE session_id=? ORDER BY id DESC LIMIT ?",
            (session_id, n),
        ).fetchall()
    return [{"role": r, "content": c} for r, c in reversed(rows)]


def search_memory(query: str, n: int = 4) -> list:
    try:
        count = _collection.count()
        if count == 0:
            return []
        results = _collection.query(
            query_embeddings=[_embed(query)],
            n_results=min(n, count),
        )
        return results["documents"][0]
    except Exception as e:
        log.warning(f"ChromaDB search skipped: {e}")
        return []
