from fastapi import APIRouter, HTTPException
from sqlalchemy import select

from ..models import User
from ..schemas import (
    LoginRequest,
    NewUserRequest,
    UpdateUserRequest,
    UserOut,
    UserResponse,
)
from ..security import (
    DUMMY_HASH,
    CurrentUser,
    Db,
    create_token,
    hash_password,
    verify_password,
)

router = APIRouter(tags=["users"])


def user_response(user: User) -> UserResponse:
    return UserResponse(
        user=UserOut(
            email=user.email,
            token=create_token(user),
            username=user.username,
            bio=user.bio,
            image=user.image,
        )
    )


def check_unique(db: Db, field: str, value: str, own_id: int | None = None) -> None:
    query = select(User.id).where(getattr(User, field) == value, User.id != (own_id or 0))
    if db.scalar(query) is not None:
        raise HTTPException(409, {field: ["has already been taken"]})


@router.post("/users", status_code=201, response_model=UserResponse)
def register(payload: NewUserRequest, db: Db):
    new = payload.user
    check_unique(db, "username", new.username)
    check_unique(db, "email", new.email)
    user = User(username=new.username, email=new.email, password_hash=hash_password(new.password))
    db.add(user)
    db.commit()
    return user_response(user)


@router.post("/users/login", response_model=UserResponse)
def login(payload: LoginRequest, db: Db):
    user = db.scalar(select(User).where(User.email == payload.user.email))
    password_hash = user.password_hash if user else DUMMY_HASH
    if not verify_password(payload.user.password, password_hash) or user is None:
        raise HTTPException(401, {"credentials": ["are invalid"]})
    return user_response(user)


@router.get("/user", response_model=UserResponse)
def get_user(user: CurrentUser):
    return user_response(user)


@router.put("/user", response_model=UserResponse)
def update_user(payload: UpdateUserRequest, user: CurrentUser, db: Db):
    changes = payload.user.model_dump(exclude_unset=True)
    for field in ("username", "email"):
        if field in changes:
            check_unique(db, field, changes[field], user.id)
    if "password" in changes:
        user.password_hash = hash_password(changes.pop("password"))
    for field, value in changes.items():
        setattr(user, field, value)
    db.commit()
    return user_response(user)
