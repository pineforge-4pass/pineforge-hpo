"""Text files saved by users, not generated manifests or binary histories."""

import codecs


def editor_text(content: bytes) -> str:
    # Windows PowerShell redirects text as marked UTF-16. Without its mark
    # keep the existing strict UTF-8 contract; never infer encoding from NULs.
    if content.startswith((codecs.BOM_UTF16_LE, codecs.BOM_UTF16_BE)):
        return content.decode("utf-16")
    return content.decode("utf-8-sig")
