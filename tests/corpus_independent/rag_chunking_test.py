def split_text(text: str, size: int = 500, overlap: int = 50):
    chunks = []
    for i in range(0, len(text), size - overlap):
        chunks.append(text[i:i + size])
    return chunks