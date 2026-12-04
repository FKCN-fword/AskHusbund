;BEGIN FRAGMENT CODE - Do not edit anything between this and the end comment
;NEXT FRAGMENT INDEX 1
Scriptname TIF__DBOE_BeginAsk Extends TopicInfo Hidden

;BEGIN FRAGMENT Fragment_0
Function Fragment_0(ObjectReference akSpeakerRef)
Actor akSpeaker = akSpeakerRef as Actor
;BEGIN CODE
	; Husband state is computed natively by ODragonSeedNative.dll (already done when the dialogue menu opened;
	; this call repeats it synchronously and writes DBOEHusbandState / DBOEHusbandLocIdx).
	ODragonSeedNative.Refresh(akSpeaker)

	Float playerSpeechLv = Game.GetPlayer().GetActorValue("Speechcraft")
	Float targetSpeechLv = akSpeaker.GetActorValue("Speechcraft")	

	int relationship = akSpeaker.GetRelationshipRank(Game.GetPlayer())

	if(((playerSpeechLv - targetSpeechLv) + (relationship*10)) >= 30)
		akSpeaker.AddToFaction(DBOEFactionAcceptSex)
	endif

	; Widow marker: used by the after-sex dialogue conditions (per NPC, unlike DBOEHusbandState)
	If (DBOEHusbandState.GetValue() as Int == 2)
		akSpeaker.AddToFaction(DBOEWidowFaction)
	Else
		akSpeaker.RemoveFromFaction(DBOEWidowFaction)
	EndIf
;END CODE
EndFunction
;END FRAGMENT

;END FRAGMENT CODE - Do not edit anything between this and the begin comment

Faction Property DBOEFactionAcceptSex Auto
LocationAlias Property DBOEHusbandLoc Auto
GlobalVariable Property DBOEHusbandState Auto
Faction Property DBOEWidowFaction Auto
