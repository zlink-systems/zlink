using Zlink.Framework.Runtime.Actors;
using Zlink.Framework.Runtime.Spots;

namespace Zlink.Framework.Runtime.Locations;

internal static class ZLinkAggregateParticipantPayload
{
    internal static byte[] Commit(
        ZLinkPlacementObjectKind kind,
        ZLinkAuthorityGenerationTransition transition,
        ReadOnlySpan<byte> sourcePayload,
        ZLinkLocationOwnerToken owner,
        ZLinkMeshNodeDescriptorKey descriptor,
        ulong nodeGeneration
    )
    {
        if (transition == ZLinkAuthorityGenerationTransition.Preserve)
            return ZLinkRelocationAuthorityPayloadCodec
                .ApplicationPayloadOrOriginal(sourcePayload)
                .ToArray();

        var ownerGeneration = checked((ulong)owner.LeaseGeneration);
        if (
            kind == ZLinkPlacementObjectKind.Actor
            && ZLinkActorAuthorityPayloadCodec.TryDecodeRelocating(sourcePayload, out var actor)
        )
            return ZLinkActorAuthorityPayloadCodec.Encode(
                actor with
                {
                    OwnerId = owner.OwnerId,
                    OwnerLeaseGeneration = ownerGeneration,
                    MeshName = descriptor.MeshName,
                    NodeRid = descriptor.Rid,
                    NodeGeneration = nodeGeneration,
                }
            );

        if (kind is ZLinkPlacementObjectKind.UserSpot or ZLinkPlacementObjectKind.InstanceSpot)
            sourcePayload = ZLinkRelocationAuthorityPayloadCodec.ApplicationPayloadOrOriginal(
                sourcePayload
            );

        if (
            kind == ZLinkPlacementObjectKind.UserSpot
            && ZLinkUserSpotAuthorityPayloadCodec.TryDecode(sourcePayload, out var user)
        )
            return ZLinkUserSpotAuthorityPayloadCodec.Encode(
                user with
                {
                    OwnerId = owner.OwnerId,
                    OwnerLeaseGeneration = ownerGeneration,
                    MeshName = descriptor.MeshName,
                    NodeRid = descriptor.Rid,
                    NodeGeneration = nodeGeneration,
                }
            );

        if (
            kind == ZLinkPlacementObjectKind.InstanceSpot
            && ZLinkInstanceSpotAuthorityPayloadCodec.TryDecode(sourcePayload, out var instance)
        )
            return ZLinkInstanceSpotAuthorityPayloadCodec.Encode(
                instance with
                {
                    OwnerId = owner.OwnerId,
                    OwnerLeaseGeneration = ownerGeneration,
                    MeshName = descriptor.MeshName,
                    NodeRid = descriptor.Rid,
                    NodeGeneration = nodeGeneration,
                }
            );

        throw new ZLinkRelocationDataLostException(
            $"Relocation participant kind '{kind}' has an invalid authority payload."
        );
    }
}
