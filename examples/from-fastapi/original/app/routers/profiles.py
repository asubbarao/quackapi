from fastapi import APIRouter, HTTPException
from sqlalchemy import select

from ..models import User
from ..schemas import Profile, ProfileResponse
from ..security import CurrentUser, Db, OptionalUser

router = APIRouter(prefix="/profiles", tags=["profiles"])


def profile_of(user: User, viewer: User | None) -> Profile:
    return Profile(
        username=user.username,
        bio=user.bio,
        image=user.image,
        following=viewer is not None and user in viewer.following,
    )


def get_user_or_404(db: Db, username: str) -> User:
    user = db.scalar(select(User).where(User.username == username))
    if user is None:
        raise HTTPException(404, {"profile": ["not found"]})
    return user


@router.get("/{username}", response_model=ProfileResponse)
def get_profile(username: str, viewer: OptionalUser, db: Db):
    return ProfileResponse(profile=profile_of(get_user_or_404(db, username), viewer))


@router.post("/{username}/follow", response_model=ProfileResponse)
def follow(username: str, viewer: CurrentUser, db: Db):
    user = get_user_or_404(db, username)
    if user is viewer:
        raise HTTPException(422, {"profile": ["can't be your own"]})
    viewer.following.add(user)
    db.commit()
    return ProfileResponse(profile=profile_of(user, viewer))


@router.delete("/{username}/follow", response_model=ProfileResponse)
def unfollow(username: str, viewer: CurrentUser, db: Db):
    user = get_user_or_404(db, username)
    viewer.following.discard(user)
    db.commit()
    return ProfileResponse(profile=profile_of(user, viewer))
