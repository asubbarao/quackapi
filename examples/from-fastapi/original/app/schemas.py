from datetime import UTC, datetime
from typing import Annotated, Any

from pydantic import AfterValidator, BaseModel, ConfigDict, Field, field_validator
from pydantic.alias_generators import to_camel

NonEmpty = Annotated[str, Field(min_length=1)]
Email = Annotated[str, Field(pattern=r"^[^@\s]+@[^@\s]+\.[^@\s]+$")]
# SQLite forgets the time zone; everything we store is UTC.
UtcDatetime = Annotated[datetime, AfterValidator(lambda value: value.replace(tzinfo=UTC))]


def not_null(value: Any) -> Any:
    """For PATCH-like bodies: a field may be left out, but not set to null."""
    if value is None:
        raise ValueError("can't be null")
    return value


# ---------- users ----------


class LoginUser(BaseModel):
    email: str
    password: str


class LoginRequest(BaseModel):
    user: LoginUser


class NewUser(BaseModel):
    username: Annotated[str, Field(min_length=1, max_length=64)]
    email: Email
    password: Annotated[str, Field(min_length=8)]


class NewUserRequest(BaseModel):
    user: NewUser


class UpdateUser(BaseModel):
    email: Email | None = None
    username: Annotated[str, Field(min_length=1, max_length=64)] | None = None
    password: Annotated[str, Field(min_length=8)] | None = None
    bio: str | None = None
    image: str | None = None

    _required = field_validator("email", "username", "password")(not_null)

    @field_validator("bio", "image")
    @classmethod
    def empty_is_none(cls, value: str | None) -> str | None:
        return value or None


class UpdateUserRequest(BaseModel):
    user: UpdateUser


class UserOut(BaseModel):
    email: str
    token: str
    username: str
    bio: str | None
    image: str | None


class UserResponse(BaseModel):
    user: UserOut


# ---------- profiles ----------


class Profile(BaseModel):
    username: str
    bio: str | None
    image: str | None
    following: bool


class ProfileResponse(BaseModel):
    profile: Profile


# ---------- articles ----------


class CamelModel(BaseModel):
    model_config = ConfigDict(alias_generator=to_camel, populate_by_name=True)


class NewArticle(CamelModel):
    title: NonEmpty
    description: NonEmpty
    body: NonEmpty
    tag_list: list[NonEmpty] = []


class NewArticleRequest(BaseModel):
    article: NewArticle


class UpdateArticle(CamelModel):
    title: NonEmpty | None = None
    description: NonEmpty | None = None
    body: NonEmpty | None = None
    tag_list: list[NonEmpty] | None = None

    _required = field_validator("title", "description", "body", "tag_list")(not_null)


class UpdateArticleRequest(BaseModel):
    article: UpdateArticle


class ArticleSummary(CamelModel):
    """An article in a list. The body is only sent with a single article."""

    slug: str
    title: str
    description: str
    tag_list: list[str]
    created_at: UtcDatetime
    updated_at: UtcDatetime
    favorited: bool
    favorites_count: int
    author: Profile


class ArticleOut(ArticleSummary):
    body: str


class ArticleResponse(BaseModel):
    article: ArticleOut


class ArticlesResponse(CamelModel):
    articles: list[ArticleSummary]
    articles_count: int


class TagsResponse(BaseModel):
    tags: list[str]


# ---------- comments ----------


class NewComment(BaseModel):
    body: NonEmpty


class NewCommentRequest(BaseModel):
    comment: NewComment


class CommentOut(CamelModel):
    id: int
    created_at: UtcDatetime
    updated_at: UtcDatetime
    body: str
    author: Profile


class CommentResponse(BaseModel):
    comment: CommentOut


class CommentsResponse(BaseModel):
    comments: list[CommentOut]
