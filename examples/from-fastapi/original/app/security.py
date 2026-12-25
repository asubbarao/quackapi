import base64
import hashlib
import hmac
import secrets
import time
from typing import Annotated

import jwt
from fastapi import Depends, HTTPException, Security
from fastapi.security import APIKeyHeader
from sqlalchemy.orm import Session

from .config import JWT_ALGORITHM, JWT_SECRET, TOKEN_LIFETIME_SECONDS
from .database import get_db
from .models import User

PBKDF2_ROUNDS = 600_000

# "Authorization: Token <jwt>" is not Bearer, so HTTPBearer does not fit.
token_header = APIKeyHeader(name="Authorization", scheme_name="Token", auto_error=False)


def hash_password(password: str) -> str:
    salt = secrets.token_urlsafe(16)
    digest = hashlib.pbkdf2_hmac("sha256", password.encode(), salt.encode(), PBKDF2_ROUNDS)
    return f"pbkdf2_sha256${PBKDF2_ROUNDS}${salt}${base64.b64encode(digest).decode()}"


def verify_password(password: str, password_hash: str) -> bool:
    _, rounds, salt, expected = password_hash.split("$")
    digest = hashlib.pbkdf2_hmac("sha256", password.encode(), salt.encode(), int(rounds))
    return hmac.compare_digest(base64.b64encode(digest).decode(), expected)


# Checked when nobody has the e-mail address, so that the time a login takes does not tell.
DUMMY_HASH = hash_password("nobody's password")


def create_token(user: User) -> str:
    now = int(time.time())
    claims = {"sub": str(user.id), "iat": now, "exp": now + TOKEN_LIFETIME_SECONDS}
    return jwt.encode(claims, JWT_SECRET, algorithm=JWT_ALGORITHM)


def get_optional_user(
    authorization: Annotated[str | None, Security(token_header)],
    db: Annotated[Session, Depends(get_db)],
) -> User | None:
    """The caller, or None without a token. A bad token is a 401 on every route."""
    if authorization is None:
        return None
    scheme, _, token = authorization.partition(" ")
    try:
        if scheme != "Token":
            raise jwt.InvalidTokenError
        claims = jwt.decode(token, JWT_SECRET, algorithms=[JWT_ALGORITHM])
        user = db.get(User, int(claims["sub"]))
    except (jwt.InvalidTokenError, KeyError, ValueError):
        user = None
    if user is None:
        raise HTTPException(401, {"token": ["is invalid"]}, {"WWW-Authenticate": "Token"})
    return user


def get_current_user(user: Annotated[User | None, Depends(get_optional_user)]) -> User:
    if user is None:
        raise HTTPException(401, {"token": ["is missing"]}, {"WWW-Authenticate": "Token"})
    return user


CurrentUser = Annotated[User, Depends(get_current_user)]
OptionalUser = Annotated[User | None, Depends(get_optional_user)]
Db = Annotated[Session, Depends(get_db)]
