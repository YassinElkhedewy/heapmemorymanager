/*
    File : HmmFree.c
    Desc : Heap Memory Manager free function
*/

#include "Hmm.h"
#include "hmmneeds.h"

/* Frees a block, merges it with free neighbours and shrinks the heap if possible. */
void HmmFree(void *ptr)
{
  /* free(NULL) does nothing */
  if (ptr == NULL)
  {
    return;
  }
  /* the header sits right before the user's data */
  blkheader_t *blk = (blkheader_t *)((unsigned char *)ptr - OVERHEADSIZE);
  /* already free: ignore the double free */
  if (isfree(blk))
  {
    return;
  }
  insertfreeblk(blk);
  /* merge with the next block first, so blk is still a valid header */
  mergeblk(blk);
  /* prevsize is 0 only for the first block in the heap */
  if (blk->prevsize != 0)
  {
    /* go back over the previous block's data and header */
    unsigned char *prevblkptr = (unsigned char *)blk - OVERHEADSIZE - blk->prevsize;
    blkheader_t *prevblk = (blkheader_t *)prevblkptr;
    if (isfree(prevblk))
    {
      /* the previous block absorbs blk as its free next neighbour */
      mergeblk(prevblk);
    }
  }
  heapshrink();
}