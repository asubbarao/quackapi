import re
import unicodedata
from datetime import UTC, datetime
from typing import Annotated

from fastapi import APIRouter, HTTPException, Query, Response
from sqlalchemy import Select, func, select

from ..models import Article, Tag, User, article_tags
from ..schemas import (
    ArticleOut,
    ArticleResponse,
    ArticlesResponse,
    ArticleSummary,
    NewArticleRequest,
    TagsResponse,
    UpdateArticleRequest,
)
from ..security import CurrentUser, Db, OptionalUser
from .profiles import profile_of

router = APIRouter(tags=["articles"])

Limit = Annotated[int, Query(ge=1, le=100)]
Offset = Annotated[int, Query(ge=0)]


# ---------- helpers ----------


def article_fields(article: Article, viewer: User | None) -> dict:
    return dict(
        slug=article.slug,
        title=article.title,
        description=article.description,
        tag_list=[tag.name for tag in article.tags],
        created_at=article.created_at,
        updated_at=article.updated_at,
        favorited=viewer in article.favorited_by,
        favorites_count=len(article.favorited_by),
        author=profile_of(article.author, viewer),
    )


def article_response(article: Article, viewer: User | None) -> ArticleResponse:
    return ArticleResponse(article=ArticleOut(**article_fields(article, viewer), body=article.body))


def articles_response(
    db: Db, query: Select, viewer: User | None, limit: int, offset: int
) -> ArticlesResponse:
    total = db.scalar(select(func.count()).select_from(query.subquery()))
    page = query.order_by(Article.created_at.desc(), Article.id.desc())
    articles = db.scalars(page.limit(limit).offset(offset))
    return ArticlesResponse(
        articles=[ArticleSummary(**article_fields(a, viewer)) for a in articles],
        articles_count=total,
    )


def get_article_or_404(db: Db, slug: str) -> Article:
    article = db.scalar(select(Article).where(Article.slug == slug))
    if article is None:
        raise HTTPException(404, {"article": ["not found"]})
    return article


def get_own_article(db: Db, slug: str, user: User) -> Article:
    article = get_article_or_404(db, slug)
    if article.author_id != user.id:
        raise HTTPException(403, {"article": ["is not yours"]})
    return article


def unique_slug(db: Db, title: str, own_id: int = 0) -> str:
    """'How to train' -> how-to-train, then how-to-train-2 and so on when it is taken."""
    text = unicodedata.normalize("NFKD", title).encode("ascii", "ignore").decode().lower()
    base = re.sub(r"[^a-z0-9]+", "-", text).strip("-") or "article"
    slug, n = base, 1
    while db.scalar(select(Article.id).where(Article.slug == slug, Article.id != own_id)):
        n += 1
        slug = f"{base}-{n}"
    return slug


def get_tags(db: Db, names: list[str]) -> list[Tag]:
    names = sorted(set(names))
    known = {tag.name: tag for tag in db.scalars(select(Tag).where(Tag.name.in_(names)))}
    return [known.get(name) or Tag(name=name) for name in names]


# ---------- reading ----------


@router.get("/articles", response_model=ArticlesResponse)
def list_articles(
    viewer: OptionalUser,
    db: Db,
    tag: str | None = None,
    author: str | None = None,
    favorited: str | None = None,
    limit: Limit = 20,
    offset: Offset = 0,
):
    query = select(Article)
    if tag is not None:
        query = query.where(Article.tags.any(Tag.name == tag))
    if author is not None:
        query = query.where(Article.author.has(User.username == author))
    if favorited is not None:
        query = query.where(Article.favorited_by.any(User.username == favorited))
    return articles_response(db, query, viewer, limit, offset)


# Before /articles/{slug}, or "feed" would be taken for a slug.
@router.get("/articles/feed", response_model=ArticlesResponse)
def feed(viewer: CurrentUser, db: Db, limit: Limit = 20, offset: Offset = 0):
    query = select(Article).where(Article.author_id.in_([u.id for u in viewer.following]))
    return articles_response(db, query, viewer, limit, offset)


@router.get("/articles/{slug}", response_model=ArticleResponse)
def get_article(slug: str, viewer: OptionalUser, db: Db):
    return article_response(get_article_or_404(db, slug), viewer)


@router.get("/tags", response_model=TagsResponse, tags=["tags"])
def list_tags(db: Db):
    names = select(Tag.name).join(article_tags).distinct().order_by(Tag.name)
    return TagsResponse(tags=list(db.scalars(names)))


# ---------- writing ----------


@router.post("/articles", status_code=201, response_model=ArticleResponse)
def create_article(payload: NewArticleRequest, user: CurrentUser, db: Db):
    new = payload.article
    article = Article(
        slug=unique_slug(db, new.title),
        title=new.title,
        description=new.description,
        body=new.body,
        author=user,
        tags=get_tags(db, new.tag_list),
    )
    db.add(article)
    db.commit()
    return article_response(article, user)


@router.put("/articles/{slug}", response_model=ArticleResponse)
def update_article(slug: str, payload: UpdateArticleRequest, user: CurrentUser, db: Db):
    article = get_own_article(db, slug, user)
    changes = payload.article.model_dump(exclude_unset=True)
    if "title" in changes:
        article.slug = unique_slug(db, changes["title"], article.id)
    if "tag_list" in changes:
        article.tags = get_tags(db, changes.pop("tag_list"))
    for field, value in changes.items():
        setattr(article, field, value)
    article.updated_at = datetime.now(UTC)
    db.commit()
    return article_response(article, user)


@router.delete("/articles/{slug}", status_code=204)
def delete_article(slug: str, user: CurrentUser, db: Db):
    db.delete(get_own_article(db, slug, user))
    db.commit()
    return Response(status_code=204)


@router.post("/articles/{slug}/favorite", response_model=ArticleResponse)
def favorite(slug: str, user: CurrentUser, db: Db):
    article = get_article_or_404(db, slug)
    article.favorited_by.add(user)
    db.commit()
    return article_response(article, user)


@router.delete("/articles/{slug}/favorite", response_model=ArticleResponse)
def unfavorite(slug: str, user: CurrentUser, db: Db):
    article = get_article_or_404(db, slug)
    article.favorited_by.discard(user)
    db.commit()
    return article_response(article, user)
