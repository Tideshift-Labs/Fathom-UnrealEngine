#include "Audit/AuditExtensionRegistry.h"
#include "FathomUELinkModule.h"
#include "UObject/Class.h"

FAuditExtensionRegistry& FAuditExtensionRegistry::Get()
{
	static FAuditExtensionRegistry Instance;
	return Instance;
}

void FAuditExtensionRegistry::RegisterExtension(FExtension&& Extension)
{
	Extension.WitnessClasses.RemoveAll([&Extension](const UClass* Class)
	{
		return !ensureMsgf(Class != nullptr && !Class->HasAnyClassFlags(CLASS_CompiledFromBlueprint),
			TEXT("Fathom: extension '%s' lists a null or Blueprint witness class; only native classes are allowed"),
			*Extension.Name.ToString());
	});

	UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Registered audit extension '%s'"), *Extension.Name.ToString());
	Extensions.Add(MoveTemp(Extension));
	++Generation;
	ExtensionRegistered.Broadcast();
}

void FAuditExtensionRegistry::UnregisterExtension(FName Name)
{
	Extensions.RemoveAll([Name](const FExtension& Ext) { return Ext.Name == Name; });
	UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Unregistered audit extension '%s'"), *Name.ToString());
}
