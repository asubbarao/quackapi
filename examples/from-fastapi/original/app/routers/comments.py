from fastapi import APIRouter, HTTPException, Response
from sqlalchemy import select

from ..models import Comment, User
from ..schemas import CommentOut, CommentResponse, CommentsResponse, NewCommentRequest
from ..security import CurrentUser, Db, OptionalUser
from .articles import get_article_or_404
from .profiles import profile_of

router = APIRouter(prefix="/articles/{slug}/comments", tags=["comments"])


def comment_out(comment: Comment, viewer: User | None) -> CommentOut:
    return CommentOut(
        id=comment.id,
        created_at=comment.created_at,
        updated_at=comment.updated_at,
        body=comment.body,
        author=profile_of(comment.author, viewer),
    )


@router.get("", response_model=CommentsResponse)
def list_comments(slug: str, viewer: OptionalUser, db: Db):
    article = get_article_or_404(db, slug)
    comments = db.scalars(
        select(Comment).where(Comment.article_id == article.id).order_by(Comment.id)
    )
    return CommentsResponse(comments=[comment_out(c, viewer) for c in comments])


@router.post("", status_code=201, response_model=CommentResponse)
def add_comment(slug: str, payload: NewCommentRequest, user: CurrentUser, db: Db):
    article = get_article_or_404(db, slug)
    comment = Comment(body=payload.comment.body, article_id=article.id, author=user)
    db.add(comment)
    db.commit()
    return CommentResponse(comment=comment_out(comment, user))


@router.delete("/{comment_id}", status_code=204)
def delete_comment(slug: str, comment_id: int, user: CurrentUser, db: Db):
    article = get_article_or_404(db, slug)
    comment = db.get(Comment, comment_id)
    if comment is None or comment.article_id != article.id:
        raise HTTPException(404, {"comment": ["not found"]})
    if comment.author_id != user.id:
        raise HTTPException(403, {"comment": ["is not yours"]})
    db.delete(comment)
    db.commit()
    return Response(status_code=204)
