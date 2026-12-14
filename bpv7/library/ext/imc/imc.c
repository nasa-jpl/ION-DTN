/*
 *	imc.c:		implementation of the extension definition
 *			functions for the IPN Multicast block.
 *
 *	Copyright (c) 2020, California Institute of Technology.
 *	ALL RIGHTS RESERVED.  U.S. Government Sponsorship
 *	acknowledged.
 *
 *	Author: Scott Burleigh, JPL
 */

#include "bpP.h"
#include "bei.h"
#include "imc.h"

int	imc_offer(ExtensionBlock *blk, Bundle *bundle)
{
	/* Parameter intentionally unused. */
	(void)bundle;

	/*	Block must be offered as a placeholder to enable
	 *	later extension block processing.			*/

	blk->dataLength = 0;	/*	Will know length at dequeue.	*/
	blk->length = 0;
	blk->size = 1;		/*	Just to keep block alive.	*/
	blk->object = 0;
	return 0;
}

int	imc_serialize(ExtensionBlock *blk, Bundle *bundle)
{
	Sdr		sdr = getIonsdr();
	int		nbrOfDestinationNodes;
	int		bufferLength;
	unsigned char	*dataBuffer;
	unsigned char	*cursor;
	uvast		uvtemp;
	SdrObject	elt;
	int		result;

	if (bundle->destinations == 0)
	{
		return 0;	/*	IMC block is unnecessary.	*/
	}

	nbrOfDestinationNodes = sdr_list_length(sdr, bundle->destinations);
	if (nbrOfDestinationNodes == 0)
	{
		return 0;	/*	IMC block is unnecessary.	*/
	}

	/*	Insert the new list of destinations into the block.	*/

	bufferLength = 9 * (nbrOfDestinationNodes + 1);
	dataBuffer = MTAKE(bufferLength);
	if (dataBuffer == NULL)
	{
		putErrmsg("No space for constructing IMC block.", NULL);
		return -1;
	}

	cursor = dataBuffer;
	uvtemp = nbrOfDestinationNodes;
	oK(cbor_encode_array_open(uvtemp, &cursor));
	for (elt = sdr_list_first(sdr, bundle->destinations); elt;
			elt = sdr_list_next(sdr, elt))
	{
		uvtemp = (uvast) sdr_list_data(sdr, elt);
		oK(cbor_encode_integer(uvtemp, &cursor));
	}

	blk->dataLength = cursor - dataBuffer;
	result = serializeExtBlk(blk, (char *) dataBuffer);
	MRELEASE(dataBuffer);
	return result;
}

void	imc_release(ExtensionBlock *blk)
{
	Sdr	sdr = getIonsdr();

	if (blk->object)
	{
		sdr_free(sdr, blk->object);
	}

	return;
}

int	imc_record(ExtensionBlock *sdrBlk, AcqExtBlock *ramBlk)
{
	Sdr	sdr = getIonsdr();

	if (ramBlk->size == 0)
	{
		return 0;
	}

	sdrBlk->size = ramBlk->size;
	sdrBlk->object = sdr_malloc(sdr, sdrBlk->size);
	if (sdrBlk->object == 0)
	{
		putErrmsg("Not enough heap space for IMC block.", NULL);
		return -1;
	}

	sdr_write(sdr, sdrBlk->object, (char *) (ramBlk->object), sdrBlk->size);
	return 0;
}

int	imc_copy(ExtensionBlock *newBlk, ExtensionBlock *oldBlk)
{
	Sdr	sdr = getIonsdr();
	char	*buffer;

	newBlk->size = oldBlk->size;	/*	Possible bogus size.	*/
	if (oldBlk->object == 0)
	{
		return 0;
	}

	buffer = MTAKE(newBlk->size);
	if (buffer == NULL)
	{
		putErrmsg("Not enough memory for IMC block buffer.", NULL);
		return -1;
	}

	newBlk->object = sdr_malloc(sdr, newBlk->size);
	if (newBlk->object == 0)
	{
		MRELEASE(buffer);
		putErrmsg("Not enough heap space for IMC block.", NULL);
		return -1;
	}

	sdr_read(sdr, buffer, oldBlk->object, oldBlk->size);
	sdr_write(sdr, newBlk->object, buffer, newBlk->size);
	MRELEASE(buffer);
	return 0;
}

int	imc_processOnDequeue(ExtensionBlock *blk, Bundle *bundle, void *ctxt)
{
	/* Parameter intentionally unused. */
	(void)ctxt;

	Sdr	sdr = getIonsdr();

	if (blk->object)
	{
		/*	No longer need the old list of destinations.	*/

		sdr_free(sdr, blk->object);
		blk->object = 0;
	}

	blk->size = 0;	/*	Zero out object size, bogus or not.	*/
	return imc_serialize(blk, bundle);
}

int	imc_parse(AcqExtBlock *blk, AcqWorkArea *wk)
{
	unsigned char	*cursor;
	unsigned int	unparsedBytes = blk->dataLength;
	uvast		nbrOfDestinationNodes = 0;
	uvast		*destinationNodesArray;
	uvast		*destinationNode;
	uvast		uvtemp;
	uvast		i;

	/* Parameter intentionally unused. */
	(void)wk;

	if (blk->parsed)	/*	E.g., by BSL			*/
	{
		return 1;
	}

	if (unparsedBytes < 1)
	{
		writeMemo("[?] Can't decode IMC block.");
		return 0;		/*	Malformed.		*/
	}

	cursor = blk->bytes + (blk->length - blk->dataLength);
	if (cbor_decode_array_open(&nbrOfDestinationNodes, &cursor,
				&unparsedBytes) < 1)
	{
		writeMemo("[?] Can't decode IMC block array.");
		return 0;
	}

	/*	Each destination node number occupies at least one byte
	 *	on the wire, so a declared node count that exceeds the
	 *	number of unparsed bytes remaining in the block is
	 *	malformed.  Rejecting it here also prevents a large
	 *	64-bit nbrOfDestinationNodes from overflowing the 32-bit
	 *	blk->size below: the product would be truncated, MTAKE
	 *	would under-allocate, and the loop (bounded by the full
	 *	64-bit count) would write out of bounds.		*/
	if (nbrOfDestinationNodes > unparsedBytes)
	{
		writeMemo("[?] IMC block destination count too large.");
		return 0;		/*	Malformed.		*/
	}

	if (nbrOfDestinationNodes == 0)
	{
		writeMemo("[?] IMC block has no destination nodes.");
		return 0;		/*	Malformed.		*/
	}

	blk->size = nbrOfDestinationNodes * sizeof(uvast);
	blk->object = MTAKE(blk->size);
	if (blk->object == NULL)
	{
		putErrmsg("Can't acquire IMC block.", itoa(blk->size));
		return -1;
	}

	destinationNodesArray = blk->object;
	for (i = 0, destinationNode = destinationNodesArray;
			i < nbrOfDestinationNodes; i++, destinationNode++)
	{
		if (cbor_decode_integer(&uvtemp, CborAny, &cursor,
				&unparsedBytes) < 1)
		{
			writeMemo("[?] Can't decode destination node.");
			MRELEASE(blk->object);
			return 0;	/*	Malformed.		*/
		}

		*destinationNode = uvtemp;
	}

	if (unparsedBytes != 0)
	{
		writeMemo("[?] Excess bytes at end of IMC block.");
		MRELEASE(blk->object);
		return 0;		/*	Malformed.		*/
	}

	blk->parsed = 1;
	return 1;
}

int	imc_check(AcqExtBlock *blk, AcqWorkArea *wk)
{
	/* Parameters intentionally unused. */
	(void)blk;
	(void)wk;

	return 1;
}

void	imc_clear(AcqExtBlock *blk)
{
	if (blk->object)
	{
		MRELEASE(blk->object);
	}

	return;
}
