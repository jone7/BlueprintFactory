#include "NiagaraJsonGenerator.h"
#include "NiagaraSystem.h"
#include "NiagaraEmitter.h"
#include "NiagaraScript.h"
#include "NiagaraEffectType.h"
#include "NiagaraMeshRendererProperties.h"
#include "NiagaraSpriteRendererProperties.h"
#include "NiagaraGraph.h"
#include "NiagaraScriptSource.h"
#include "NiagaraNodeInput.h"
#include "NiagaraNodeOutput.h"
#include "NiagaraNodeCustomHlsl.h"
#include "NiagaraNodeAssignment.h"
#include "NiagaraNodeFunctionCall.h"
#include "ViewModels/Stack/NiagaraParameterHandle.h"
#include "NiagaraSystemFactoryNew.h"
#include "NiagaraEditorUtilities.h"
#include "ViewModels/Stack/NiagaraStackGraphUtilities.h"
#include "EdGraphSchema_Niagara.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/ScopeExit.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialInterface.h"
#include "UObject/UnrealType.h"
#include "UObject/SavePackage.h"
#include "Editor.h"

// 编辑器生成细节集中于本 Builder，运动参数来自 JSON；不存在四色专用运动分支。
class FLeafNiagaraBuilder
{
public:
	// 本次生成的系统，动态输入脚本嵌入此资产生命周期。
	UNiagaraSystem* System = nullptr;
	// 新复制的发射器，所有变更发生在输出实例而非引擎模板。
	UNiagaraEmitter* Emitter = nullptr;
	// 发射器模块栈图，仅用于编辑器生成。
	UNiagaraGraph* Graph = nullptr;
	// 绑定一个已声明的系统用户参数默认值。
	template<typename T> void Parameter(const FNiagaraTypeDefinition& Type, const TCHAR* Name, const T& Value)
	{
		const FNiagaraVariable Variable(Type, Name);
		System->GetExposedParameters().AddParameter(Variable);
		System->GetExposedParameters().SetParameterData(reinterpret_cast<const uint8*>(&Value), Variable);
	}
	// 创建返回单一属性值的动态输入；公式由受限预设持有，JSON 不能注入代码。
	UNiagaraScript* Expression(const FNiagaraVariable& Variable, const FString& Code)
	{
		UNiagaraScript* Script = NewObject<UNiagaraScript>(Emitter);
		Script->SetUsage(ENiagaraScriptUsage::DynamicInput);
		UNiagaraScriptSource* Source = NewObject<UNiagaraScriptSource>(Script);
		UNiagaraGraph* ExpressionGraph = NewObject<UNiagaraGraph>(Source);
		ExpressionGraph->Schema = UEdGraphSchema_Niagara::StaticClass();
		Source->NodeGraph = ExpressionGraph;
		Script->SetLatestSource(Source);
		Script->GetLatestScriptData()->ModuleUsageBitmask = -1;
		UNiagaraNodeInput* Input = NewObject<UNiagaraNodeInput>(ExpressionGraph);
		Input->Input = FNiagaraVariable(FNiagaraTypeDefinition::GetParameterMapDef(), TEXT("Map"));
		Input->Usage = ENiagaraInputNodeUsage::Parameter;
		ExpressionGraph->AddNode(Input, false, false);
		Input->CreateNewGuid();
		static_cast<UEdGraphNode*>(Input)->AllocateDefaultPins();
		UNiagaraNodeCustomHlsl* Custom = NewObject<UNiagaraNodeCustomHlsl>(ExpressionGraph);
		Custom->ScriptUsage = ENiagaraScriptUsage::DynamicInput;
		Custom->Signature.Name = TEXT("LeafValue");
		Custom->Signature.Inputs.Add(Input->Input);
		Custom->Signature.Outputs.Add(FNiagaraVariable(Variable.GetType(), TEXT("Value")));
		Custom->Signature.bRequiresContext = true;
		// CustomHlsl 为明确的反射属性，使用反射写入避免依赖 NiagaraEditor 未导出的私有编辑方法。
		FindFProperty<FStrProperty>(Custom->GetClass(), TEXT("CustomHlsl"))->SetPropertyValue_InContainer(Custom, Code);
		ExpressionGraph->AddNode(Custom, false, false);
		Custom->CreateNewGuid();
		static_cast<UEdGraphNode*>(Custom)->AllocateDefaultPins();
		UNiagaraNodeOutput* Output = NewObject<UNiagaraNodeOutput>(ExpressionGraph);
		Output->ScriptType = ENiagaraScriptUsage::DynamicInput;
		Output->Outputs.Add(FNiagaraVariable(Variable.GetType(), TEXT("Value")));
		ExpressionGraph->AddNode(Output, false, false);
		Output->CreateNewGuid();
		static_cast<UEdGraphNode*>(Output)->AllocateDefaultPins();
		Input->FindPinChecked(TEXT("Input"), EGPD_Output)->MakeLinkTo(Custom->FindPinChecked(TEXT("Map"), EGPD_Input));
		Custom->FindPinChecked(TEXT("Value"), EGPD_Output)->MakeLinkTo(Output->FindPinChecked(TEXT("Value"), EGPD_Input));
		return Script;
	}
	// 在唯一模块栈上增加属性赋值，动态输入读取系统参数和已有粒子属性。
	void Assign(UNiagaraNodeOutput& Output, const FNiagaraTypeDefinition& Type, const TCHAR* Name, const FString& Code)
	{
		const FNiagaraVariable Variable(Type, Name);
		UNiagaraNodeAssignment* Assignment = FNiagaraStackGraphUtilities::AddParameterModuleToStack(
			{Variable}, Output, INDEX_NONE, {FString()});
		const FNiagaraParameterHandle Handle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(
			FNiagaraParameterHandle(*(TEXT("Module.") + Variable.GetName().ToString())), Assignment);
		UEdGraphPin& Pin = FNiagaraStackGraphUtilities::GetOrCreateStackFunctionInputOverridePin(*Assignment, Handle, Type, FGuid(), FGuid());
		UNiagaraNodeFunctionCall* Dynamic = nullptr;
		FNiagaraStackGraphUtilities::SetDynamicInputForFunctionInput(Pin, Expression(Variable, Code), Dynamic);
	}
	// 序列化一个作者数组为有限浮点向量，类型长度已经由入口校验。
	static FVector Vector(const TSharedPtr<FJsonObject>& Json, const TCHAR* Key)
	{
		const auto& Array = Json->GetArrayField(Key);
		return FVector(Array[0]->AsNumber(), Array[1]->AsNumber(), Array[2]->AsNumber());
	}
	// 保存输出与自身 EffectType，调用者据返回值判定真实磁盘写入是否成功。
	static bool Save(UObject* Asset)
	{
		Asset->MarkPackageDirty();
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		Args.SaveFlags = SAVE_NoError;
		return UPackage::SavePackage(Asset->GetOutermost(), Asset,
			*FPackageName::LongPackageNameToFilename(Asset->GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension()), Args);
	}
};

namespace
{
	/** 图集配方只声明资产与局部粒子运动，原有两个配方仍由各自基础逻辑处理。 */
	struct FLocalSpriteFlipbookSpec
	{
		/** 资产标识及可选只读 EffectType。 */
		FString Name, Material, Atlas, EffectType;
		/** 唯一材质绑定名与渲染朝向。 */
		FName MaterialParameter;
		bool bLocalFacing = false;
		bool bBlendFrames = false;
		/** 图集尺寸和闭区间帧索引。 */
		FIntPoint Grid, Frames;
		/** 秒、厘米与每秒厘米。 */
		FVector2f Lifetime, SpriteSize;
		FVector3f SpawnExtent, Velocity;
		FBox Bounds;
	};

	/** 只接收确实可转换成 Niagara 浮点参数的 JSON 数组。 */
	bool ReadFlipbookNumbers(const FJsonObject& Json, const TCHAR* Field, TArrayView<double> Target)
	{
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		if (!Json.TryGetArrayField(Field, Values) || Values->Num() != Target.Num()) return false;
		for (int32 Index = 0; Index < Target.Num(); ++Index)
		{
			double& Value = Target[Index];
			if ((*Values)[Index]->Type != EJson::Number || !(*Values)[Index]->TryGetNumber(Value)
				|| !FMath::IsFinite(Value) || !FMath::IsFinite(float(Value)))
				return false;
		}
		return true;
	}

	/** 发布的资源使用项目内对象路径，避免相对目录或编辑器模板依赖。 */
	bool ReadFlipbookAsset(const FJsonObject& Json, const TCHAR* Field, FString& Path)
	{
		return Json.HasTypedField<EJson::String>(Field) && Json.TryGetStringField(Field, Path)
			&& Path.StartsWith(TEXT("/Game/"), ESearchCase::CaseSensitive)
			&& FPackageName::IsValidObjectPath(Path) && !FPackageName::ObjectPathToObjectName(Path).IsEmpty()
			&& Path.Contains(TEXT("."));
	}

	/** 校验 GPU/CPU 都以 float 表示的整数帧索引和实际运动包围盒。 */
	bool ParseLocalSpriteFlipbook(const FJsonObject& Json, FLocalSpriteFlipbookSpec& Spec, FString& Error)
	{
		const TSet<FString> Allowed = {TEXT("SchemaVersion"), TEXT("Preset"), TEXT("Name"), TEXT("DefaultMaterial"),
			TEXT("AtlasTexture"), TEXT("EffectTypePath"), TEXT("MaterialParameter"), TEXT("SpawnRate"), TEXT("SpawnHalfExtent"),
			TEXT("LocalVelocity"), TEXT("Lifetime"), TEXT("SizeRange"), TEXT("SubImageSize"), TEXT("FrameRange"),
			TEXT("FixedBoundsMin"), TEXT("FixedBoundsMax"), TEXT("FacingMode"), TEXT("BlendFrames")};
		for (const auto& Pair : Json.Values)
		{
			const FString Key(Pair.Key);
			if (!Allowed.Contains(Key)) { Error = TEXT("Unknown field: ") + Key; return false; }
		}

		FString MaterialParameter;
		if (!Json.HasTypedField<EJson::Number>(TEXT("SchemaVersion"))
			|| !Json.HasTypedField<EJson::String>(TEXT("Name")) || !Json.TryGetStringField(TEXT("Name"), Spec.Name) || Spec.Name.IsEmpty()
			|| !ReadFlipbookAsset(Json, TEXT("DefaultMaterial"), Spec.Material)
			|| !ReadFlipbookAsset(Json, TEXT("AtlasTexture"), Spec.Atlas)
			|| (Json.HasField(TEXT("EffectTypePath")) && !ReadFlipbookAsset(Json, TEXT("EffectTypePath"), Spec.EffectType))
			|| !Json.TryGetStringField(TEXT("MaterialParameter"), MaterialParameter)
			|| !MaterialParameter.StartsWith(TEXT("User."), ESearchCase::CaseSensitive)
			|| MaterialParameter.Len() <= 5 || MaterialParameter.Len() > 64
			|| MaterialParameter.Contains(TEXT("..")) || MaterialParameter.EndsWith(TEXT(".")))
		{ Error = TEXT("Invalid asset identity or MaterialParameter."); return false; }
		for (const TCHAR Character : MaterialParameter.Mid(5))
			if (!FChar::IsAlnum(Character) && Character != TEXT('_') && Character != TEXT('.'))
			{ Error = TEXT("Invalid MaterialParameter name."); return false; }
		Spec.MaterialParameter = FName(*MaterialParameter);
		if (Spec.MaterialParameter == TEXT("User.SpawnRate") || Spec.MaterialParameter == TEXT("User.SpawnHalfExtent")
			|| Spec.MaterialParameter == TEXT("User.LocalVelocity") || Spec.MaterialParameter == TEXT("User.Lifetime")
			|| Spec.MaterialParameter == TEXT("User.SizeRange") || Spec.MaterialParameter == TEXT("User.FrameRange"))
		{ Error = TEXT("MaterialParameter conflicts with a typed User input."); return false; }

		double SpawnRate = 0.0;
		if (Json.HasField(TEXT("SpawnRate")) && (!Json.HasTypedField<EJson::Number>(TEXT("SpawnRate"))
			|| !Json.TryGetNumberField(TEXT("SpawnRate"), SpawnRate) || SpawnRate != 0.0))
		{ Error = TEXT("LocalSpriteFlipbook must have zero default SpawnRate."); return false; }
		FString Facing = TEXT("Camera");
		if ((Json.HasField(TEXT("FacingMode")) && !Json.TryGetStringField(TEXT("FacingMode"), Facing))
			|| (Facing != TEXT("Camera") && Facing != TEXT("LocalAxes"))
			|| (Json.HasField(TEXT("BlendFrames")) && (!Json.HasTypedField<EJson::Boolean>(TEXT("BlendFrames"))
				|| !Json.TryGetBoolField(TEXT("BlendFrames"), Spec.bBlendFrames))))
		{ Error = TEXT("Invalid FacingMode or BlendFrames."); return false; }
		Spec.bLocalFacing = Facing == TEXT("LocalAxes");

		double Grid[2], Frames[2], Lifetime[2], Size[2], Extent[3], Velocity[3], Min[3], Max[3];
		if (!ReadFlipbookNumbers(Json, TEXT("SubImageSize"), Grid) || !ReadFlipbookNumbers(Json, TEXT("FrameRange"), Frames)
			|| !ReadFlipbookNumbers(Json, TEXT("Lifetime"), Lifetime) || !ReadFlipbookNumbers(Json, TEXT("SizeRange"), Size)
			|| !ReadFlipbookNumbers(Json, TEXT("SpawnHalfExtent"), Extent) || !ReadFlipbookNumbers(Json, TEXT("LocalVelocity"), Velocity)
			|| !ReadFlipbookNumbers(Json, TEXT("FixedBoundsMin"), Min) || !ReadFlipbookNumbers(Json, TEXT("FixedBoundsMax"), Max))
		{ Error = TEXT("Invalid numeric array in LocalSpriteFlipbook."); return false; }

		// 索引键入 float；连续精确的整数范围决定最大可验证帧数。
		constexpr double MaxExactFloatIndex = 1 << 24;
		const double FrameCount = Grid[0] * Grid[1];
		if (Grid[0] < 1 || Grid[1] < 1 || FrameCount > MaxExactFloatIndex
			|| FMath::FloorToDouble(Grid[0]) != Grid[0] || FMath::FloorToDouble(Grid[1]) != Grid[1]
			|| Frames[0] < 0 || Frames[1] < Frames[0] || Frames[1] >= FrameCount
			|| FMath::FloorToDouble(Frames[0]) != Frames[0] || FMath::FloorToDouble(Frames[1]) != Frames[1])
		{ Error = TEXT("Invalid atlas dimensions or inclusive frame range."); return false; }
		Spec.Grid = FIntPoint(int32(Grid[0]), int32(Grid[1]));
		Spec.Frames = FIntPoint(int32(Frames[0]), int32(Frames[1]));
		if (!(float(Lifetime[0]) > 0) || Lifetime[1] < Lifetime[0] || !(float(Size[0]) > 0) || !(float(Size[1]) > 0))
		{ Error = TEXT("Lifetime must be positive and ordered; both sprite sizes must be positive."); return false; }
		Spec.Lifetime = FVector2f(float(Lifetime[0]), float(Lifetime[1]));
		Spec.SpriteSize = FVector2f(float(Size[0]), float(Size[1]));
		Spec.SpawnExtent = FVector3f(float(Extent[0]), float(Extent[1]), float(Extent[2]));
		Spec.Velocity = FVector3f(float(Velocity[0]), float(Velocity[1]), float(Velocity[2]));
		Spec.Bounds = FBox(FVector(Min[0], Min[1], Min[2]), FVector(Max[0], Max[1], Max[2]));
		// 任意朝向的正方形以半对角线包住，运动使用 Niagara 实际存放的数值。
		const double Margin = double(FMath::Max(Spec.SpriteSize.X, Spec.SpriteSize.Y)) * UE_SQRT_2 * 0.5;
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			const double End = double(Spec.Velocity[Axis]) * Spec.Lifetime.Y;
			const double E = Spec.SpawnExtent[Axis];
			if (E <= 0 || Min[Axis] > -E + FMath::Min(0.0, End) - Margin
				|| Max[Axis] < E + FMath::Max(0.0, End) + Margin)
			{ Error = TEXT("Fixed bounds must cover the local trajectory and largest sprite."); return false; }
		}
		return true;
	}

	/** 内嵌动态输入的图是回读的事实来源，避免把原 JSON 当成已安装连线。 */
	bool HasFlipbookExpression(UNiagaraGraph* Graph, FName Variable, const FString& Expected)
	{
		if (!Graph) return false;
		TArray<UNiagaraNodeAssignment*> Assignments;
		Graph->GetNodesOfClass(Assignments);
		for (UNiagaraNodeAssignment* Assignment : Assignments)
		{
			if (!Assignment->GetAssignmentTargets().ContainsByPredicate(
				[Variable](const FNiagaraVariable& Target) { return Target.GetName() == Variable; })) continue;
			const FNiagaraParameterHandle Handle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(
				FNiagaraParameterHandle(*(TEXT("Module.") + Variable.ToString())), Assignment);
			const UEdGraphPin* Input = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(*Assignment, Handle);
			if (!Input || Input->LinkedTo.Num() != 1) continue;
			const auto* Dynamic = Cast<UNiagaraNodeFunctionCall>(Input->LinkedTo[0]->GetOwningNode());
			const UNiagaraScriptSource* Source = Dynamic ? Dynamic->GetFunctionScriptSource() : nullptr;
			if (!Source || !Source->NodeGraph) continue;
			TArray<UNiagaraNodeCustomHlsl*> Expressions;
			Source->NodeGraph->GetNodesOfClass(Expressions);
			if (Expressions.Num() != 1) continue;
			const auto* Property = FindFProperty<FStrProperty>(Expressions[0]->GetClass(), TEXT("CustomHlsl"));
			if (Property && Property->GetPropertyValue_InContainer(Expressions[0]) == Expected) return true;
		}
		return false;
	}

	/** 验证发射率来自 User 参数的图连线。 */
	bool HasFlipbookRateLink(UNiagaraGraph* Graph, const FNiagaraVariable& Rate)
	{
		if (!Graph) return false;
		TArray<UNiagaraNodeFunctionCall*> Modules;
		Graph->GetNodesOfClass(Modules);
		for (UNiagaraNodeFunctionCall* Module : Modules)
		{
			if (!Module->FunctionScript
				|| Module->FunctionScript->GetPathName() != TEXT("/Niagara/Modules/Emitter/SpawnRate.SpawnRate")) continue;
			const FNiagaraParameterHandle Handle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(
				FNiagaraParameterHandle(TEXT("Module.SpawnRate")), Module);
			const UEdGraphPin* Input = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(*Module, Handle);
			if (Input && Input->LinkedTo.Num() == 1)
			{
				const UEdGraphPin* Linked = Input->LinkedTo[0];
				if (Linked->PinName == Rate.GetName()
					&& GetDefault<UEdGraphSchema_Niagara>()->PinToTypeDefinition(Linked) == Rate.GetType())
					return true;
			}
		}
		return false;
	}

	/** 分图集格数，不信任运行时改过的帧范围，始终将索引限制在有效格内。 */
	FString MakeFlipbookFrameExpression(FIntPoint Grid, bool bBlendFrames)
	{
		const int32 MaxIndex = Grid.X * Grid.Y - 1;
		const FString First = FString::Printf(TEXT("floor(clamp(User.FrameRange.x, 0.0, %d.0))"), MaxIndex);
		const FString Last = FString::Printf(TEXT("max(%s, floor(clamp(User.FrameRange.y, 0.0, %d.0)))"), *First, MaxIndex);
		const FString Frame = FString::Printf(TEXT("min(%s, %s + (%s - %s + 1.0) * saturate(Particles.Age / Particles.Lifetime))"),
			*Last, *First, *Last, *First);
		return bBlendFrames ? Frame : TEXT("floor(") + Frame + TEXT(")");
	}

	/** 回读编译过的系统、类型化默认值、渲染器与实际连线；旧摘要字段继续保留。 */
	bool DescribeLocalSpriteFlipbook(UNiagaraSystem& System, FJsonObject& Json)
	{
		const auto& Store = System.GetExposedParameters();
		const FNiagaraVariable Rate(FNiagaraTypeDefinition::GetFloatDef(), TEXT("User.SpawnRate"));
		const FNiagaraVariable Extent(FNiagaraTypeDefinition::GetVec3Def(), TEXT("User.SpawnHalfExtent"));
		const FNiagaraVariable Velocity(FNiagaraTypeDefinition::GetVec3Def(), TEXT("User.LocalVelocity"));
		const FNiagaraVariable Range(FNiagaraTypeDefinition::GetVec2Def(), TEXT("User.FrameRange"));
		if (Store.IndexOf(Velocity) == INDEX_NONE || System.GetEmitterHandles().Num() != 1) return false;
		const auto Instance = System.GetEmitterHandles()[0].GetInstance();
		const auto* Data = Instance.GetEmitterData();
		if (!Data || Data->GetRenderers().Num() != 1) return false;
		const auto* Sprite = Cast<UNiagaraSpriteRendererProperties>(Data->GetRenderers()[0]);
		const auto* Source = Cast<UNiagaraScriptSource>(Data->GraphSource);
		if (!Sprite || !Source) return false;
		const FNiagaraVariable& MaterialVariable = Sprite->MaterialUserParamBinding.Parameter;
		const bool bTypedMaterial = MaterialVariable.GetType() == FNiagaraTypeDefinition(UMaterialInterface::StaticClass())
			&& Store.IndexOf(MaterialVariable) != INDEX_NONE;
		const auto* Material = bTypedMaterial ? Cast<UMaterialInterface>(Store.GetUObject(MaterialVariable).Get()) : nullptr;
		const auto RateValue = Store.GetParameterOptionalValue<float>(Rate);
		const auto ExtentValue = Store.GetParameterOptionalValue<FVector3f>(Extent);
		const auto RangeValue = Store.GetParameterOptionalValue<FVector2f>(Range);
		const auto Motion = Store.GetParameterValue<FVector3f>(Velocity);
		const auto Grid = FIntPoint(int32(Sprite->SubImageSize.X), int32(Sprite->SubImageSize.Y));
		const bool bValidGrid = Grid.X > 0 && Grid.Y > 0 && int64(Grid.X) * Grid.Y <= (1 << 24);
		const bool bFrameLinked = bValidGrid
			&& HasFlipbookExpression(Source->NodeGraph, TEXT("Particles.SubImageIndex"), MakeFlipbookFrameExpression(Grid, Sprite->bSubImageBlend))
			&& Sprite->SubImageIndexBinding.GetParamMapBindableVariable().GetName() == TEXT("Particles.SubImageIndex");
		const bool bFrameDefaultsValid = RangeValue.IsSet() && bValidGrid && RangeValue->X >= 0
			&& RangeValue->X <= RangeValue->Y && RangeValue->Y < int64(Grid.X) * Grid.Y;
		const bool bRateLinked = HasFlipbookRateLink(Source->NodeGraph, Rate);
		const bool bExtentLinked = HasFlipbookExpression(Source->NodeGraph, TEXT("Particles.FlipbookOrigin"),
			TEXT("(Particles.FlipbookSeed * 2.0 - 1.0) * User.SpawnHalfExtent"))
			&& HasFlipbookExpression(Source->NodeGraph, TEXT("Particles.Position"), TEXT("Particles.FlipbookOrigin"));
		const bool bMotionLinked = HasFlipbookExpression(Source->NodeGraph, TEXT("Particles.Position"),
			TEXT("Particles.FlipbookOrigin + User.LocalVelocity * Particles.Age"));
		const bool bMaterialBound = Material && Material == Sprite->Material.Get();
		Json.SetStringField(TEXT("preset"), TEXT("LocalSpriteFlipbook"));
		Json.SetBoolField(TEXT("localSpace"), Data->bLocalSpace);
		Json.SetBoolField(TEXT("spawnRateLinked"), bRateLinked);
		Json.SetBoolField(TEXT("spawnHalfExtentLinked"), bExtentLinked);
		Json.SetBoolField(TEXT("localVelocityLinked"), bMotionLinked);
		Json.SetBoolField(TEXT("subImageIndexLinked"), bFrameLinked);
		Json.SetBoolField(TEXT("userMaterial"), bMaterialBound);
		Json.SetStringField(TEXT("materialParameter"), MaterialVariable.GetName().ToString());
		Json.SetStringField(TEXT("defaultMaterial"), Material ? Material->GetPathName() : FString());
		Json.SetStringField(TEXT("facingMode"), Sprite->FacingMode == ENiagaraSpriteFacingMode::CustomFacingVector
			? TEXT("LocalAxes") : TEXT("Camera"));
		Json.SetBoolField(TEXT("blendFrames"), Sprite->bSubImageBlend);
		const auto Numbers = [](std::initializer_list<double> Values)
		{
			TArray<TSharedPtr<FJsonValue>> Result;
			for (double Value : Values) Result.Add(MakeShared<FJsonValueNumber>(Value));
			return Result;
		};
		Json.SetArrayField(TEXT("atlasSize"), Numbers({double(Grid.X), double(Grid.Y)}));
		Json.SetArrayField(TEXT("localVelocity"), Numbers({Motion.X, Motion.Y, Motion.Z}));
		if (RateValue.IsSet()) Json.SetNumberField(TEXT("spawnRate"), *RateValue);
		if (ExtentValue.IsSet()) Json.SetArrayField(TEXT("spawnHalfExtent"), Numbers({ExtentValue->X, ExtentValue->Y, ExtentValue->Z}));
		if (RangeValue.IsSet()) Json.SetArrayField(TEXT("frameRange"), Numbers({RangeValue->X, RangeValue->Y}));
		TSharedRef<FJsonObject> Types = MakeShared<FJsonObject>();
		if (RateValue.IsSet()) Types->SetStringField(TEXT("User.SpawnRate"), TEXT("float"));
		if (ExtentValue.IsSet()) Types->SetStringField(TEXT("User.SpawnHalfExtent"), TEXT("vec3"));
		if (bTypedMaterial) Types->SetStringField(MaterialVariable.GetName().ToString(), TEXT("UMaterialInterface"));
		Json.SetObjectField(TEXT("parameterTypes"), Types);
		TArray<TSharedPtr<FJsonValue>> Textures;
		if (Material)
		{
			TArray<UTexture*> Used;
			Material->GetUsedTextures(Used);
			for (const UTexture* Texture : Used)
				if (Texture) Textures.Add(MakeShared<FJsonValueString>(Texture->GetPathName()));
		}
		Json.SetArrayField(TEXT("materialTextures"), MoveTemp(Textures));
		const bool bVerified = Data->bLocalSpace && Data->SimTarget == ENiagaraSimTarget::CPUSim
			&& bRateLinked && RateValue.IsSet() && *RateValue == 0.f && ExtentValue.IsSet() && bExtentLinked
			&& bMotionLinked && bMaterialBound && bFrameLinked && bFrameDefaultsValid && System.bFixedBounds;
		Json.SetBoolField(TEXT("flipbookBindingsVerified"), bVerified);
		return bVerified;
	}

	/** 在临时文件通过保存后，以 Windows 不可覆盖的移动原语发布唯一 System。 */
	bool SaveNewFlipbook(UNiagaraSystem* System, const FString& Filename)
	{
		auto& Files = FPlatformFileManager::Get().GetPlatformFile();
		FPackagePath PublishedPath;
		if (!FPackagePath::TryFromMountedName(Filename, PublishedPath)
			|| Files.FileExists(*Filename) || !Files.CreateDirectoryTree(*FPaths::GetPath(Filename))) return false;
		const FString Temporary = FPaths::CreateTempFilename(*FPaths::ProjectSavedDir(), TEXT("NiagaraFlipbook-"), TEXT(".uasset"));
		ON_SCOPE_EXIT { if (Files.FileExists(*Temporary)) Files.DeleteFile(*Temporary); };
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		Args.SaveFlags = SAVE_NoError | SAVE_KeepDirty;
		if (!UPackage::SavePackage(System->GetOutermost(), System, *Temporary, Args)
			|| !Files.MoveFile(*Filename, *Temporary)) return false;
		System->GetOutermost()->SetLoadedPath(PublishedPath);
		System->GetOutermost()->SetDirtyFlag(false);
		FAssetRegistryModule::AssetCreated(System);
		return true;
	}

	/** 占用判断也覆盖尚未保存的包，避免重入时替换编辑器中另一位作者的新对象。 */
	bool IsFlipbookOutputOccupied(const FString& Output, const FString& Filename)
	{
		return FindPackage(nullptr, *Output) || FPackageName::DoesPackageExist(Output)
			|| IFileManager::Get().FileExists(*Filename);
	}

	/** 从相同合法栈建立项目内资产，只保存经过编译且真实连线的局部发射器。 */
	UNiagaraSystem* GenerateLocalSpriteFlipbook(const FJsonObject& Json, const FString& Output)
	{
		FLocalSpriteFlipbookSpec Spec;
		FString Error;
		if (!ParseLocalSpriteFlipbook(Json, Spec, Error) || FPaths::GetBaseFilename(Output) != Spec.Name) return nullptr;
		const FString Filename = FPackageName::LongPackageNameToFilename(Output, FPackageName::GetAssetPackageExtension());
		if (IsFlipbookOutputOccupied(Output, Filename))
		{
			UE_LOG(LogTemp, Warning, TEXT("LocalSpriteFlipbook output already exists: %s"), *Output);
			return nullptr;
		}
		auto* Material = LoadObject<UMaterialInterface>(nullptr, *Spec.Material);
		const auto* Atlas = LoadObject<UTexture2D>(nullptr, *Spec.Atlas);
		auto* Effect = Spec.EffectType.IsEmpty() ? nullptr : LoadObject<UNiagaraEffectType>(nullptr, *Spec.EffectType);
		auto* Minimal = LoadObject<UNiagaraEmitter>(nullptr, TEXT("/Niagara/DefaultAssets/Templates/Emitters/Minimal.Minimal"));
		auto* SpawnRateModule = LoadObject<UNiagaraScript>(nullptr, TEXT("/Niagara/Modules/Emitter/SpawnRate.SpawnRate"));
		if (!Material || !Atlas || (!Effect && !Spec.EffectType.IsEmpty()) || !Minimal || !SpawnRateModule
			|| !Material->GetUsageByFlag(MATUSAGE_NiagaraSprites) || Atlas->GetSizeX() <= 0 || Atlas->GetSizeY() <= 0
			|| Atlas->GetSizeX() % Spec.Grid.X != 0 || Atlas->GetSizeY() % Spec.Grid.Y != 0)
		{
			UE_LOG(LogTemp, Warning, TEXT("LocalSpriteFlipbook dependencies or atlas dimensions invalid: %s"), *Output);
			return nullptr;
		}
		TArray<UTexture*> Used;
		Material->GetUsedTextures(Used);
		if (!Used.Contains(Atlas))
		{
			UE_LOG(LogTemp, Warning, TEXT("LocalSpriteFlipbook material does not use the requested atlas: %s"), *Output);
			return nullptr;
		}
		if (IsFlipbookOutputOccupied(Output, Filename)) return nullptr;

		UPackage* Package = CreatePackage(*Output);
		FLeafNiagaraBuilder Builder;
		Builder.System = NewObject<UNiagaraSystem>(Package, *Spec.Name, RF_Public | RF_Standalone | RF_Transactional);
		bool bPublished = false;
		ON_SCOPE_EXIT
		{
			if (!bPublished)
			{
				Builder.System->ClearFlags(RF_Public | RF_Standalone);
				Builder.System->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional | REN_DoNotDirty);
				Builder.System->MarkAsGarbage();
				Package->SetDirtyFlag(false);
				Package->MarkAsGarbage();
			}
		};
		UNiagaraSystemFactoryNew::InitializeSystem(Builder.System, true);
		FNiagaraEditorUtilities::AddEmitterToSystem(*Builder.System, *Minimal, Minimal->GetExposedVersion().VersionGuid);
		if (Builder.System->GetEmitterHandles().Num() != 1) return nullptr;
		const auto& Handle = Builder.System->GetEmitterHandles()[0];
		Builder.Emitter = Handle.GetInstance().Emitter;
		const FGuid Version = Handle.GetInstance().Version;
		auto* Data = Builder.Emitter ? Builder.Emitter->GetEmitterData(Version) : nullptr;
		auto* Source = Data ? Cast<UNiagaraScriptSource>(Data->GraphSource) : nullptr;
		if (!Data || !Source || !Source->NodeGraph) return nullptr;
		Builder.Graph = Source->NodeGraph;
		Data->bLocalSpace = true;
		Data->SimTarget = ENiagaraSimTarget::CPUSim;
		Data->bRequiresPersistentIDs = false;

		TArray<UNiagaraNodeOutput*> Outputs;
		Builder.Graph->GetNodesOfClass(Outputs);
		UNiagaraNodeOutput* Spawn = nullptr;
		UNiagaraNodeOutput* Update = nullptr;
		UNiagaraNodeOutput* EmitterUpdate = nullptr;
		for (auto* Node : Outputs)
		{
			if (Node->ScriptType == ENiagaraScriptUsage::ParticleSpawnScript) Spawn = Node;
			if (Node->ScriptType == ENiagaraScriptUsage::ParticleUpdateScript) Update = Node;
			if (Node->ScriptType == ENiagaraScriptUsage::EmitterUpdateScript) EmitterUpdate = Node;
		}
		if (!Spawn || !Update || !EmitterUpdate) return nullptr;
		const FNiagaraTypeDefinition Float = FNiagaraTypeDefinition::GetFloatDef();
		const FNiagaraTypeDefinition Vec2 = FNiagaraTypeDefinition::GetVec2Def();
		const FNiagaraTypeDefinition Vec3 = FNiagaraTypeDefinition::GetVec3Def();
		const FNiagaraTypeDefinition Position = FNiagaraTypeDefinition::GetPositionDef();
		Builder.Parameter(Float, TEXT("User.SpawnRate"), 0.f);
		Builder.Parameter(Vec3, TEXT("User.SpawnHalfExtent"), Spec.SpawnExtent);
		Builder.Parameter(Vec3, TEXT("User.LocalVelocity"), Spec.Velocity);
		Builder.Parameter(Vec2, TEXT("User.Lifetime"), Spec.Lifetime);
		Builder.Parameter(Vec2, TEXT("User.SizeRange"), Spec.SpriteSize);
		Builder.Parameter(Vec2, TEXT("User.FrameRange"), FVector2f(float(Spec.Frames.X), float(Spec.Frames.Y)));
		const FNiagaraVariable MaterialVariable(FNiagaraTypeDefinition(UMaterialInterface::StaticClass()), Spec.MaterialParameter);
		Builder.System->GetExposedParameters().AddParameter(MaterialVariable);
		Builder.System->GetExposedParameters().SetUObject(Material, MaterialVariable);
		auto* Rate = FNiagaraStackGraphUtilities::AddScriptModuleToStack(SpawnRateModule, *EmitterUpdate);
		if (!Rate) return nullptr;
		const auto RateHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(FNiagaraParameterHandle(TEXT("Module.SpawnRate")), Rate);
		auto& RatePin = FNiagaraStackGraphUtilities::GetOrCreateStackFunctionInputOverridePin(*Rate, RateHandle, Float, FGuid(), FGuid());
		FNiagaraStackGraphUtilities::SetLinkedParameterValueForFunctionInput(RatePin, FNiagaraVariable(Float, TEXT("User.SpawnRate")), {});
		Builder.Assign(*Spawn, Vec3, TEXT("Particles.FlipbookSeed"),
			TEXT("frac(sin(((float)Particles.UniqueID + 1.0) * float3(12.9898, 78.233, 39.425)) * 43758.5453)"));
		Builder.Assign(*Spawn, Float, TEXT("Particles.Lifetime"), TEXT("lerp(User.Lifetime.x, User.Lifetime.y, Particles.FlipbookSeed.x)"));
		Builder.Assign(*Spawn, FNiagaraTypeDefinition::GetColorDef(), TEXT("Particles.Color"), TEXT("float4(1.0, 1.0, 1.0, 1.0)"));
		Builder.Assign(*Spawn, Position, TEXT("Particles.FlipbookOrigin"), TEXT("(Particles.FlipbookSeed * 2.0 - 1.0) * User.SpawnHalfExtent"));
		Builder.Assign(*Spawn, Position, TEXT("Particles.Position"), TEXT("Particles.FlipbookOrigin"));
		Builder.Assign(*Update, Position, TEXT("Particles.Position"), TEXT("Particles.FlipbookOrigin + User.LocalVelocity * Particles.Age"));
		const FString Frame = MakeFlipbookFrameExpression(Spec.Grid, Spec.bBlendFrames);
		for (auto* Node : {Spawn, Update})
		{
			Builder.Assign(*Node, Float, TEXT("Particles.SubImageIndex"), Frame);
			Builder.Assign(*Node, Vec2, TEXT("Particles.SpriteSize"),
				TEXT("float2(1.0, 1.0) * lerp(User.SizeRange.x, User.SizeRange.y, saturate(Particles.Age / Particles.Lifetime))"));
		}
		if (Spec.bLocalFacing)
		{
			Builder.Assign(*Spawn, Vec3, TEXT("Particles.SpriteFacing"), TEXT("float3(0.0, 1.0, 0.0)"));
			Builder.Assign(*Spawn, Vec3, TEXT("Particles.SpriteAlignment"), TEXT("float3(0.0, 0.0, 1.0)"));
		}

		const auto OldRenderers = Data->GetRenderers();
		for (auto* Old : OldRenderers) Builder.Emitter->RemoveRenderer(Old, Version);
		auto* Sprite = NewObject<UNiagaraSpriteRendererProperties>(Builder.Emitter);
		Sprite->Material = Material;
		Sprite->MaterialUserParamBinding.Parameter = MaterialVariable;
		Sprite->FacingMode = Spec.bLocalFacing ? ENiagaraSpriteFacingMode::CustomFacingVector : ENiagaraSpriteFacingMode::FaceCamera;
		Sprite->Alignment = Spec.bLocalFacing ? ENiagaraSpriteAlignment::CustomAlignment : ENiagaraSpriteAlignment::Unaligned;
		Sprite->SubImageSize = FVector2D(Spec.Grid.X, Spec.Grid.Y);
		Sprite->bSubImageBlend = Spec.bBlendFrames;
		Builder.Emitter->AddRenderer(Sprite, Version);
		Data->FixedBounds = Spec.Bounds;
		Builder.System->bFixedBounds = true;
		Builder.System->SetFixedBounds(Spec.Bounds);
		if (Effect) Builder.System->SetEffectType(Effect);

		Builder.System->RequestCompile(true);
		Builder.System->WaitForCompilationComplete(false, false);
		const TArray<UNiagaraScript*> Scripts = {Builder.System->GetSystemSpawnScript(), Builder.System->GetSystemUpdateScript(),
			Data->SpawnScriptProps.Script.Get(), Data->UpdateScriptProps.Script.Get()};
		bool bScriptsCompiled = true;
		for (const auto* Script : Scripts)
		{
			const auto Status = Script ? Script->GetLastCompileStatus() : ENiagaraScriptCompileStatus::NCS_Error;
			if (Status == ENiagaraScriptCompileStatus::NCS_UpToDate || Status == ENiagaraScriptCompileStatus::NCS_UpToDateWithWarnings)
				continue;
			bScriptsCompiled = false;
			if (Script)
				UE_LOG(LogTemp, Warning, TEXT("LocalSpriteFlipbook script %s: %s"), *Script->GetName(), *Script->GetVMExecutableData().ErrorMsg);
		}
		TSharedRef<FJsonObject> Readback = MakeShared<FJsonObject>();
		if (!bScriptsCompiled || !Builder.System->IsValid() || !Builder.System->IsReadyToRun() || Builder.System->GetEmitterCompiledData().Num() != 1
			|| Builder.System->GetEmitterSpawnInfoAccessors(0).IsEmpty() || !DescribeLocalSpriteFlipbook(*Builder.System, *Readback))
		{
			UE_LOG(LogTemp, Warning, TEXT("LocalSpriteFlipbook compile or binding verification failed: %s"), *Output);
			return nullptr;
		}
		bPublished = SaveNewFlipbook(Builder.System, Filename);
		if (!bPublished) UE_LOG(LogTemp, Warning, TEXT("LocalSpriteFlipbook could not save a fresh output: %s"), *Output);
		return bPublished ? Builder.System : nullptr;
	}
}

// 外部作者 JSON 在唯一入口校验类型、有限数值和完整轨迹；效果大小、密度和裁剪预算由配置决定。
bool UNiagaraJsonGenerator::ValidateJsonDefinition(const FString& Document, FString& OutError)
{
	OutError.Reset();
	TSharedPtr<FJsonObject> Json;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Document), Json) || !Json)
	{
		OutError = TEXT("JSON must be an object."); return false;
	}
	double Version = 0;
	FString Preset;
	if (!Json->TryGetNumberField(TEXT("SchemaVersion"), Version) || Version != 1
		|| !Json->TryGetStringField(TEXT("Preset"), Preset))
	{
		OutError = TEXT("Expected SchemaVersion=1 and a supported Preset."); return false;
	}
	if (Preset == TEXT("LocalSpriteFlipbook"))
	{
		FLocalSpriteFlipbookSpec Spec;
		return ParseLocalSpriteFlipbook(*Json, Spec, OutError);
	}
	if (Preset != TEXT("LeafFall") && Preset != TEXT("SmokeSprite"))
	{
		OutError = TEXT("Supported presets are LeafFall, SmokeSprite and LocalSpriteFlipbook."); return false;
	}
    const bool bSmoke = Preset == TEXT("SmokeSprite");
    TSet<FString> Allowed = {TEXT("SchemaVersion"), TEXT("Preset"), TEXT("Name"),
        TEXT("DefaultMaterial"), TEXT("EffectTypePath"), TEXT("SpawnRate"), TEXT("Lifetime"),
        TEXT("SpawnHalfExtent"), TEXT("WindVelocity"), TEXT("SwayStrength"), TEXT("RotationRate"),
        TEXT("CullDistanceCm"), TEXT("MaxInstances"), TEXT("FixedBoundsMin"), TEXT("FixedBoundsMax")};
    if (bSmoke) Allowed.Append({TEXT("SizeRange"), TEXT("RiseSpeed"), TEXT("Opacity"), TEXT("Color"),
        TEXT("SubImageSize"), TEXT("FrameRange"), TEXT("FlipbookRate"), TEXT("Seed")});
    else Allowed.Append({TEXT("Meshes"), TEXT("ScaleRange"), TEXT("FallSpeed")});
	for (const auto& Field : Json->Values)
	{
		const FString Key(Field.Key);
		if (!Allowed.Contains(Key)) { OutError = TEXT("Unknown field: ") + Key; return false; }
	}
	for (const TCHAR* Key : {TEXT("Name"), TEXT("DefaultMaterial"), TEXT("EffectTypePath")})
	{
		FString Value;
		if (!Json->TryGetStringField(Key, Value) || Value.IsEmpty()) { OutError = FString(TEXT("Missing string: ")) + Key; return false; }
	}
    if (!bSmoke)
    {
	const TArray<TSharedPtr<FJsonValue>>* Meshes = nullptr;
	if (!Json->TryGetArrayField(TEXT("Meshes"), Meshes) || Meshes->Num() < 1 || Meshes->Num() > 8)
	{
		OutError = TEXT("Meshes must contain 1..8 asset paths."); return false;
	}
	for (const auto& Mesh : *Meshes)
	{
		FString Path;
		if (!Mesh->TryGetString(Path) || !Path.StartsWith(TEXT("/Game/"))) { OutError = TEXT("Invalid mesh asset path."); return false; }
	}
    }
	// 作者 JSON 决定效果参数；这里仅校验符号与运行时数值表示，不写入某棵树的调优上限。
	TArray<FString> ScalarKeys = {TEXT("SpawnRate"), TEXT("SwayStrength"), TEXT("RotationRate"), TEXT("CullDistanceCm"), TEXT("MaxInstances")};
    if (bSmoke) ScalarKeys.Append({TEXT("RiseSpeed"), TEXT("Opacity"), TEXT("FlipbookRate"), TEXT("Seed")});
    else ScalarKeys.Add(TEXT("FallSpeed"));
    for (const FString& Key : ScalarKeys)
	{
		double Value = 0;
		if (!Json->TryGetNumberField(Key, Value) || !FMath::IsFinite(Value) || !FMath::IsFinite(float(Value)) || Value < 0
			|| ((FString(Key) == TEXT("FallSpeed") || FString(Key) == TEXT("CullDistanceCm")) && Value == 0)
			|| (FString(Key) == TEXT("MaxInstances") && (Value < 1 || Value > MAX_int32)))
		{
			OutError = FString(TEXT("Invalid numeric value: ")) + Key; return false;
		}
	}
	TArray<FString> VectorKeys = {TEXT("Lifetime"), TEXT("SpawnHalfExtent"), TEXT("WindVelocity"), TEXT("FixedBoundsMin"), TEXT("FixedBoundsMax")};
    if (bSmoke) VectorKeys.Append({TEXT("SizeRange"), TEXT("SubImageSize"), TEXT("FrameRange"), TEXT("Color")});
    else VectorKeys.Add(TEXT("ScaleRange"));
    for (const FString& Key : VectorKeys)
	{
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		const int32 Expected = Key == TEXT("Color") ? 4 :
            Key == TEXT("Lifetime") || Key == TEXT("ScaleRange") || Key == TEXT("SizeRange")
            || Key == TEXT("SubImageSize") || Key == TEXT("FrameRange") ? 2 : 3;
		if (!Json->TryGetArrayField(Key, Values) || Values->Num() != Expected)
		{
			OutError = FString(TEXT("Wrong vector size: ")) + Key; return false;
		}
		for (const auto& Entry : *Values)
		{
			double Value = 0;
			if (!Entry->TryGetNumber(Value) || !FMath::IsFinite(Value) || !FMath::IsFinite(float(Value)))
			{
				OutError = FString(TEXT("Invalid vector value: ")) + Key; return false;
			}
		}
	}
	const auto& Lifetime = Json->GetArrayField(TEXT("Lifetime"));
	const auto& Scale = Json->GetArrayField(bSmoke ? TEXT("SizeRange") : TEXT("ScaleRange"));
	if (Lifetime[0]->AsNumber() <= 0 || Lifetime[1]->AsNumber() < Lifetime[0]->AsNumber()
		|| Scale[0]->AsNumber() <= 0 || Scale[1]->AsNumber() < Scale[0]->AsNumber()
		|| FLeafNiagaraBuilder::Vector(Json, TEXT("SpawnHalfExtent")).GetMin() <= 0)
	{
		OutError = TEXT("Invalid lifetime, scale range or spawn half extent."); return false;
	}
    if (bSmoke)
    {
        const auto& Grid = Json->GetArrayField(TEXT("SubImageSize"));
        const auto& Frames = Json->GetArrayField(TEXT("FrameRange"));
        if (Json->GetNumberField(TEXT("Opacity")) > 1 || Json->GetNumberField(TEXT("RiseSpeed")) <= 0
            || Grid[0]->AsNumber() < 1 || Grid[1]->AsNumber() < 1
            || Grid[0]->AsNumber() > 64 || Grid[1]->AsNumber() > 64
            || Grid[0]->AsNumber() != FMath::FloorToDouble(Grid[0]->AsNumber())
            || Grid[1]->AsNumber() != FMath::FloorToDouble(Grid[1]->AsNumber())
            || Frames[0]->AsNumber() < 0 || Frames[1]->AsNumber() < Frames[0]->AsNumber()
            || Frames[1]->AsNumber() >= Grid[0]->AsNumber() * Grid[1]->AsNumber())
        { OutError = TEXT("Invalid smoke opacity, speed, atlas grid or frame range."); return false; }
        for (const auto& Channel : Json->GetArrayField(TEXT("Color")))
            if (Channel->AsNumber() < 0 || Channel->AsNumber() > 1)
            { OutError = TEXT("Smoke linear RGBA must be within 0..1."); return false; }
    }
	const FVector Minimum = FLeafNiagaraBuilder::Vector(Json, TEXT("FixedBoundsMin"));
	const FVector Maximum = FLeafNiagaraBuilder::Vector(Json, TEXT("FixedBoundsMax"));
	if ((Maximum - Minimum).GetMin() <= 0 || Json->GetNumberField(TEXT("MaxInstances")) != FMath::FloorToDouble(Json->GetNumberField(TEXT("MaxInstances"))))
	{
		OutError = TEXT("Bounds must be ordered; MaxInstances must be an integer."); return false;
	}
	const FString EffectPath = Json->GetStringField(TEXT("EffectTypePath"));
	if (!EffectPath.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(EffectPath)
		|| !Json->GetStringField(TEXT("DefaultMaterial")).StartsWith(TEXT("/Game/")))
	{
		OutError = TEXT("Material and EffectType must be project assets."); return false;
	}
	// 固定包围盒覆盖最久寿命、风向、摆幅与最大粒子尺寸，避免预设生成后提前裁剪。
	const FVector Extent = FLeafNiagaraBuilder::Vector(Json, TEXT("SpawnHalfExtent"));
	const FVector Wind = FLeafNiagaraBuilder::Vector(Json, TEXT("WindVelocity"));
	const double Age = Lifetime[1]->AsNumber();
	const double Margin = Json->GetNumberField(TEXT("SwayStrength")) * (bSmoke ? 2 : 1) + Scale[1]->AsNumber() * (bSmoke ? 1.2 : 10);
	const FVector End(Wind.X * Age, Wind.Y * Age, (bSmoke ? Wind.Z + Json->GetNumberField(TEXT("RiseSpeed")) : -Json->GetNumberField(TEXT("FallSpeed"))) * Age);
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		if (Minimum[Axis] > -Extent[Axis] + FMath::Min(0.0, End[Axis]) - Margin
			|| Maximum[Axis] < Extent[Axis] + FMath::Max(0.0, End[Axis]) + Margin)
		{
			OutError = TEXT("Fixed bounds do not cover the complete preset trajectory."); return false;
		}
	}
	return true;
}

// 资产回读仅返回此系统可验证的局部信息，不输出 Profile 或世界快照。
FString UNiagaraJsonGenerator::DescribeSystem(UNiagaraSystem* System)
{
	if (!System) return TEXT("{}");
	System->WaitForCompilationComplete(false, false);
	TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
	Json->SetBoolField(TEXT("valid"), System->IsValid());
	Json->SetBoolField(TEXT("ready"), System->IsReadyToRun());
	Json->SetBoolField(TEXT("fixedBounds"), System->bFixedBounds);
	Json->SetNumberField(TEXT("emitters"), System->GetEmitterHandles().Num());
	Json->SetNumberField(TEXT("compiledEmitters"), System->GetEmitterCompiledData().Num());
	Json->SetNumberField(TEXT("spawnInfoCount"), System->GetEmitterHandles().IsEmpty() ? 0 : System->GetEmitterSpawnInfoAccessors(0).Num());
	int32 MeshCount = 0, SpriteCount = 0;
	bool bWorldSpace = true, bCpu = true, bUserMaterial = true;
	for (const FNiagaraEmitterHandle& Handle : System->GetEmitterHandles())
	{
		const FVersionedNiagaraEmitterData* Data = Handle.GetInstance().GetEmitterData();
		bWorldSpace &= !Data->bLocalSpace;
		bCpu &= Data->SimTarget == ENiagaraSimTarget::CPUSim;
		for (UNiagaraRendererProperties* Properties : Data->GetRenderers())
		{
			const UNiagaraMeshRendererProperties* Renderer = Cast<UNiagaraMeshRendererProperties>(Properties);
			if (!Renderer)
            {
                const auto* Sprite = Cast<UNiagaraSpriteRendererProperties>(Properties);
                if (Sprite)
                {
                    ++SpriteCount;
                    bUserMaterial &= Sprite->MaterialUserParamBinding.Parameter.GetName() == TEXT("User.SmokeMaterial");
                    Json->SetNumberField(TEXT("atlasColumns"), Sprite->SubImageSize.X);
                    Json->SetNumberField(TEXT("atlasRows"), Sprite->SubImageSize.Y);
                }
                else bUserMaterial = false;
                continue;
            }
			MeshCount += Renderer->Meshes.Num();
			bUserMaterial &= Renderer->bOverrideMaterials && Renderer->OverrideMaterials.Num() == 1
				&& Renderer->OverrideMaterials[0].UserParamBinding.Parameter.GetName() == TEXT("User.LeafMaterial");
		}
	}
	Json->SetNumberField(TEXT("meshCount"), MeshCount);
    Json->SetNumberField(TEXT("spriteCount"), SpriteCount);
	Json->SetBoolField(TEXT("worldSpace"), bWorldSpace);
	Json->SetBoolField(TEXT("cpu"), bCpu);
	Json->SetBoolField(TEXT("userMaterial"), bUserMaterial);
	const UNiagaraEffectType* Effect = System->GetEffectType();
	Json->SetStringField(TEXT("effectType"), Effect ? Effect->GetPathName() : FString());
	if (Effect && Effect->SystemScalabilitySettings.Settings.Num() == 1)
	{
		const FNiagaraSystemScalabilitySettings& Settings = Effect->SystemScalabilitySettings.Settings[0];
		Json->SetNumberField(TEXT("maxInstances"), Settings.bCullMaxInstanceCount ? Settings.MaxInstances : 0);
		Json->SetNumberField(TEXT("cullDistance"), Settings.bCullByDistance ? Settings.MaxDistance : 0);
	}
	DescribeLocalSpriteFlipbook(*System, *Json);
	FString Report;
	FJsonSerializer::Serialize(Json, TJsonWriterFactory<>::Create(&Report));
	return Report;
}

// 生产入口与面板配方调用同一生成器；编译和保存都成功后才返回真实输出资产。
UNiagaraSystem* UNiagaraJsonGenerator::GenerateFromJson(const FString& JsonPath, const FString& OutputAssetPath)
{
	FString Document, Error;
	const FString FullPath = FPaths::IsRelative(JsonPath) ? FPaths::ProjectDir() / JsonPath : JsonPath;
	if (!FFileHelper::LoadFileToString(Document, *FullPath) || !ValidateJsonDefinition(Document, Error)
		|| !OutputAssetPath.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(OutputAssetPath)
		|| (GEditor && GEditor->PlayWorld))
	{
		UE_LOG(LogTemp, Warning, TEXT("Niagara JSON rejected: %s"), *Error); return nullptr;
	}
	TSharedPtr<FJsonObject> Json;
	FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Document), Json);
	if (Json->GetStringField(TEXT("Preset")) == TEXT("LocalSpriteFlipbook"))
		return GenerateLocalSpriteFlipbook(*Json, OutputAssetPath);
    const bool bSmoke = Json->GetStringField(TEXT("Preset")) == TEXT("SmokeSprite");
	if (FPaths::GetBaseFilename(OutputAssetPath) != Json->GetStringField(TEXT("Name"))
		|| FPaths::GetPath(Json->GetStringField(TEXT("EffectTypePath"))) != FPaths::GetPath(OutputAssetPath)) return nullptr;
	UNiagaraEmitter* Minimal = LoadObject<UNiagaraEmitter>(nullptr, TEXT("/Niagara/DefaultAssets/Templates/Emitters/Minimal.Minimal"));
	UNiagaraScript* SpawnRate = LoadObject<UNiagaraScript>(nullptr, TEXT("/Niagara/Modules/Emitter/SpawnRate.SpawnRate"));
	UMaterialInterface* Material = LoadObject<UMaterialInterface>(nullptr, *Json->GetStringField(TEXT("DefaultMaterial")));
	TArray<UStaticMesh*> Meshes;
	if (!bSmoke) for (const auto& Path : Json->GetArrayField(TEXT("Meshes")))
	{
		UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, *Path->AsString());
		if (!Mesh) return nullptr;
		Meshes.Add(Mesh);
	}
	if (!Minimal || !SpawnRate || !Material) return nullptr;
	UPackage* Package = CreatePackage(*OutputAssetPath);
	FLeafNiagaraBuilder Builder;
	Builder.System = LoadObject<UNiagaraSystem>(nullptr, *(OutputAssetPath + TEXT(".") + Json->GetStringField(TEXT("Name"))));
	if (!Builder.System)
	{
		Builder.System = NewObject<UNiagaraSystem>(Package, *Json->GetStringField(TEXT("Name")), RF_Public | RF_Standalone | RF_Transactional);
		UNiagaraSystemFactoryNew::InitializeSystem(Builder.System, true);
		FAssetRegistryModule::AssetCreated(Builder.System);
	}
	TSet<FGuid> OldHandles;
	for (const FNiagaraEmitterHandle& Handle : Builder.System->GetEmitterHandles()) OldHandles.Add(Handle.GetId());
	Builder.System->RemoveEmitterHandlesById(OldHandles);
	// 使用编辑器正式入口登记发射器并连接系统执行图，而非仅修改 Handle 数组。
	FNiagaraEditorUtilities::AddEmitterToSystem(*Builder.System, *Minimal, Minimal->GetExposedVersion().VersionGuid);
	const FNiagaraEmitterHandle Handle = Builder.System->GetEmitterHandles().Last();
	Builder.Emitter = Handle.GetInstance().Emitter;
	auto* Data = Builder.Emitter->GetLatestEmitterData();
	Data->bLocalSpace = false;
	Data->SimTarget = ENiagaraSimTarget::CPUSim;
	Data->bRequiresPersistentIDs = false;
	Builder.Graph = CastChecked<UNiagaraScriptSource>(Data->GraphSource)->NodeGraph;
	TArray<UNiagaraNodeOutput*> Outputs;
	Builder.Graph->GetNodesOfClass(Outputs);
	UNiagaraNodeOutput* Spawn = nullptr;
	UNiagaraNodeOutput* Update = nullptr;
	UNiagaraNodeOutput* EmitterUpdate = nullptr;
	for (UNiagaraNodeOutput* Output : Outputs)
	{
		if (Output->ScriptType == ENiagaraScriptUsage::ParticleSpawnScript) Spawn = Output;
		if (Output->ScriptType == ENiagaraScriptUsage::ParticleUpdateScript) Update = Output;
		if (Output->ScriptType == ENiagaraScriptUsage::EmitterUpdateScript) EmitterUpdate = Output;
	}
	if (!Spawn || !Update || !EmitterUpdate) return nullptr;
	const FNiagaraTypeDefinition Float = FNiagaraTypeDefinition::GetFloatDef();
	const FNiagaraTypeDefinition Vec3 = FNiagaraTypeDefinition::GetVec3Def();
	const auto& Lifetime = Json->GetArrayField(TEXT("Lifetime"));
	const auto& Scale = Json->GetArrayField(bSmoke ? TEXT("SizeRange") : TEXT("ScaleRange"));
	Builder.Parameter(Float, TEXT("User.SpawnRate"), float(Json->GetNumberField(TEXT("SpawnRate"))));
	Builder.Parameter(FNiagaraTypeDefinition::GetVec2Def(), TEXT("User.Lifetime"), FVector2f(Lifetime[0]->AsNumber(), Lifetime[1]->AsNumber()));
	Builder.Parameter(FNiagaraTypeDefinition::GetVec2Def(), bSmoke ? TEXT("User.SizeRange") : TEXT("User.ScaleRange"), FVector2f(Scale[0]->AsNumber(), Scale[1]->AsNumber()));
	Builder.Parameter(Vec3, TEXT("User.SpawnHalfExtent"), FVector3f(FLeafNiagaraBuilder::Vector(Json, TEXT("SpawnHalfExtent"))));
	Builder.Parameter(Vec3, TEXT("User.WindVelocity"), FVector3f(FLeafNiagaraBuilder::Vector(Json, TEXT("WindVelocity"))));
    TArray<FString> MotionKeys = {TEXT("SwayStrength"), TEXT("RotationRate")};
    if (bSmoke) MotionKeys.Append({TEXT("RiseSpeed"), TEXT("Opacity"), TEXT("FlipbookRate"), TEXT("Seed")});
    else MotionKeys.Add(TEXT("FallSpeed"));
    for (const FString& Key : MotionKeys)
        Builder.Parameter(Float, *(TEXT("User.") + Key), float(Json->GetNumberField(Key)));
    if (bSmoke)
    {
        const auto& Color = Json->GetArrayField(TEXT("Color"));
        const auto& Frames = Json->GetArrayField(TEXT("FrameRange"));
        Builder.Parameter(FNiagaraTypeDefinition::GetColorDef(), TEXT("User.Color"),
            FLinearColor(Color[0]->AsNumber(), Color[1]->AsNumber(), Color[2]->AsNumber(), Color[3]->AsNumber()));
        Builder.Parameter(FNiagaraTypeDefinition::GetVec2Def(), TEXT("User.FrameRange"), FVector2f(Frames[0]->AsNumber(), Frames[1]->AsNumber()));
    }
    const FNiagaraVariable MaterialVariable(FNiagaraTypeDefinition(UMaterialInterface::StaticClass()),
        bSmoke ? TEXT("User.SmokeMaterial") : TEXT("User.LeafMaterial"));
	Builder.System->GetExposedParameters().AddParameter(MaterialVariable);
	Builder.System->GetExposedParameters().SetUObject(Material, MaterialVariable);
	UNiagaraNodeFunctionCall* Rate = FNiagaraStackGraphUtilities::AddScriptModuleToStack(SpawnRate, *EmitterUpdate);
	const FNiagaraParameterHandle RateHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(FNiagaraParameterHandle(TEXT("Module.SpawnRate")), Rate);
	UEdGraphPin& RatePin = FNiagaraStackGraphUtilities::GetOrCreateStackFunctionInputOverridePin(*Rate, RateHandle, Float, FGuid(), FGuid());
	FNiagaraStackGraphUtilities::SetLinkedParameterValueForFunctionInput(RatePin, FNiagaraVariable(Float, TEXT("User.SpawnRate")), {});
    // 烟团为世界空间 Sprite；出口移动只影响新粒子，已出生烟团沿各自原点缓慢漂移。
    if (bSmoke)
    {
        Builder.Assign(*Spawn, Vec3, TEXT("Particles.SmokeSeed"), TEXT("frac(sin(((float)Particles.UniqueID+User.Seed)*float3(12.9898,78.233,39.425)+Engine.Owner.Position*0.01+float3(0.137,0.37,0.72))*43758.5453)"));
        Builder.Assign(*Spawn, Float, TEXT("Particles.Lifetime"), TEXT("max(0.1,lerp(User.Lifetime.x,User.Lifetime.y,Particles.SmokeSeed.x))"));
        Builder.Assign(*Spawn, FNiagaraTypeDefinition::GetPositionDef(), TEXT("Particles.Position"), TEXT("Engine.Owner.Position+(Particles.SmokeSeed*2.0-1.0)*User.SpawnHalfExtent"));
        Builder.Assign(*Spawn, FNiagaraTypeDefinition::GetPositionDef(), TEXT("Particles.SmokeOrigin"), TEXT("Particles.Position"));
        Builder.Assign(*Update, FNiagaraTypeDefinition::GetPositionDef(), TEXT("Particles.Position"), TEXT("Particles.SmokeOrigin+float3(User.WindVelocity.xy,User.RiseSpeed+User.WindVelocity.z)*Particles.Age+float3(sin(Particles.Age*0.65+Particles.SmokeSeed.x*6.283)-sin(Particles.SmokeSeed.x*6.283),cos(Particles.Age*0.55+Particles.SmokeSeed.y*6.283)-cos(Particles.SmokeSeed.y*6.283),0.0)*User.SwayStrength"));
        for (UNiagaraNodeOutput* Output : {Spawn, Update})
        {
            Builder.Assign(*Output, FNiagaraTypeDefinition::GetVec2Def(), TEXT("Particles.SpriteSize"), TEXT("float2(1.0,1.0)*max(0.1,lerp(User.SizeRange.x,User.SizeRange.y,saturate(Particles.Age/Particles.Lifetime)))*(0.8+0.4*Particles.SmokeSeed.z)"));
            Builder.Assign(*Output, Float, TEXT("Particles.SpriteRotation"), TEXT("Particles.SmokeSeed.y*360.0+Particles.Age*User.RotationRate"));
            Builder.Assign(*Output, Float, TEXT("Particles.SubImageIndex"), TEXT("clamp(User.FrameRange.x+Particles.Age*User.FlipbookRate,User.FrameRange.x,User.FrameRange.y)"));
            Builder.Assign(*Output, FNiagaraTypeDefinition::GetColorDef(), TEXT("Particles.Color"), TEXT("User.Color*float4(1.0,1.0,1.0,User.Opacity*saturate(Particles.Age/0.65)*pow(saturate(1.0-Particles.Age/Particles.Lifetime),1.3))"));
        }
    }
    else
    {
	// Niagara DynamicInput 自己生成输出赋值；这里仅提供表达式，不再嵌套语句块。
	Builder.Assign(*Spawn, Vec3, TEXT("Particles.LeafSeed"), TEXT("frac(sin((float)Particles.UniqueID*float3(12.9898,78.233,39.425)+float3(0.137,0.37,0.72))*43758.5453)"));
	Builder.Assign(*Spawn, Float, TEXT("Particles.Lifetime"), TEXT("lerp(User.Lifetime.x,User.Lifetime.y,Particles.LeafSeed.x)"));
	Builder.Assign(*Spawn, FNiagaraTypeDefinition::GetPositionDef(), TEXT("Particles.Position"), TEXT("Engine.Owner.Position+(Particles.LeafSeed*2.0-1.0)*User.SpawnHalfExtent"));
	Builder.Assign(*Spawn, FNiagaraTypeDefinition::GetPositionDef(), TEXT("Particles.LeafOrigin"), TEXT("Particles.Position"));
	Builder.Assign(*Spawn, FNiagaraTypeDefinition::GetIntDef(), TEXT("Particles.MeshIndex"), FString::Printf(TEXT("(int)floor(Particles.LeafSeed.y*%d.0)"), Meshes.Num()));
	Builder.Assign(*Spawn, FNiagaraTypeDefinition::GetColorDef(), TEXT("Particles.Color"), TEXT("float4(1.0,1.0,1.0,1.0)"));
	Builder.Assign(*Update, FNiagaraTypeDefinition::GetPositionDef(), TEXT("Particles.Position"), TEXT("Particles.LeafOrigin+float3(User.WindVelocity.xy*Particles.Age,-User.FallSpeed*Particles.Age)+float3(sin(Particles.Age*0.9+Particles.LeafSeed.x*6.283)*User.SwayStrength,cos(Particles.Age*1.1+Particles.LeafSeed.y*6.283)*User.SwayStrength,0.0)"));
	const FString ScaleCode = TEXT("float3(1.0,1.0,1.0)*lerp(User.ScaleRange.x,User.ScaleRange.y,Particles.LeafSeed.z)*saturate((Particles.Lifetime-Particles.Age)/1.2)");
	const FString RotationCode = TEXT("float4(normalize(Particles.LeafSeed+float3(0.2,0.1,0.3))*sin((Particles.LeafSeed.z*6.283+Particles.Age*User.RotationRate)*0.5),cos((Particles.LeafSeed.z*6.283+Particles.Age*User.RotationRate)*0.5))");
	for (UNiagaraNodeOutput* Output : {Spawn, Update})
	{
		Builder.Assign(*Output, Vec3, TEXT("Particles.Scale"), ScaleCode);
		Builder.Assign(*Output, FNiagaraTypeDefinition::GetQuatDef(), TEXT("Particles.MeshOrientation"), RotationCode);
	}
    }
	const auto OldRenderers = Data->GetRenderers();
	for (UNiagaraRendererProperties* Renderer : OldRenderers) Builder.Emitter->RemoveRenderer(Renderer, Builder.Emitter->GetExposedVersion().VersionGuid);
    if (bSmoke)
    {
        auto* Renderer = NewObject<UNiagaraSpriteRendererProperties>(Builder.Emitter);
        Renderer->Material = Material;
        Renderer->MaterialUserParamBinding.Parameter = MaterialVariable;
        Renderer->FacingMode = ENiagaraSpriteFacingMode::FaceCamera;
        Renderer->Alignment = ENiagaraSpriteAlignment::Unaligned;
        const auto& Grid = Json->GetArrayField(TEXT("SubImageSize"));
        Renderer->SubImageSize = FVector2D(Grid[0]->AsNumber(), Grid[1]->AsNumber());
        Renderer->bSubImageBlend = true;
        Builder.Emitter->AddRenderer(Renderer, Builder.Emitter->GetExposedVersion().VersionGuid);
    }
    else
    {
	UNiagaraMeshRendererProperties* Renderer = NewObject<UNiagaraMeshRendererProperties>(Builder.Emitter);
	Renderer->Meshes.Reset();
	for (UStaticMesh* Mesh : Meshes) { FNiagaraMeshRendererMeshProperties Entry; Entry.Mesh = Mesh; Renderer->Meshes.Add(Entry); }
	Renderer->bOverrideMaterials = true;
	FNiagaraMeshMaterialOverride Override;
	Override.ExplicitMat = Material;
	Override.UserParamBinding.Parameter = MaterialVariable;
	Renderer->OverrideMaterials.Add(Override);
	Builder.Emitter->AddRenderer(Renderer, Builder.Emitter->GetExposedVersion().VersionGuid);
    }
	const FBox Bounds(FLeafNiagaraBuilder::Vector(Json, TEXT("FixedBoundsMin")), FLeafNiagaraBuilder::Vector(Json, TEXT("FixedBoundsMax")));
	Data->FixedBounds = Bounds;
	Builder.System->bFixedBounds = true;
	Builder.System->SetFixedBounds(Bounds);
	const FString EffectPath = Json->GetStringField(TEXT("EffectTypePath"));
	UNiagaraEffectType* Effect = LoadObject<UNiagaraEffectType>(nullptr, *(EffectPath + TEXT(".") + FPaths::GetBaseFilename(EffectPath)));
	if (!Effect)
	{
		Effect = NewObject<UNiagaraEffectType>(CreatePackage(*EffectPath), *FPaths::GetBaseFilename(EffectPath), RF_Public | RF_Standalone | RF_Transactional);
		FAssetRegistryModule::AssetCreated(Effect);
	}
	Effect->UpdateFrequency = ENiagaraScalabilityUpdateFrequency::Low;
	Effect->CullReaction = ENiagaraCullReaction::DeactivateImmediateResume;
	Effect->SignificanceHandler = NewObject<UNiagaraSignificanceHandlerDistance>(Effect);
	FNiagaraSystemScalabilitySettings Settings;
	Settings.bCullByDistance = true;
	Settings.MaxDistance = Json->GetNumberField(TEXT("CullDistanceCm"));
	Settings.bCullMaxInstanceCount = true;
	Settings.MaxInstances = Json->GetIntegerField(TEXT("MaxInstances"));
	Effect->SystemScalabilitySettings.Settings = {Settings};
	Builder.System->SetEffectType(Effect);
	Data->GraphSource->ForceGraphToRecompileOnNextCheck();
	Builder.System->RequestCompile(true);
	Builder.System->WaitForCompilationComplete(false, false);
	// 显式诊断开关只导出本批编译文本到 Saved，不改变作者配置或引擎模板。
	if (FParse::Param(FCommandLine::Get(), TEXT("TreeLeafDiagnostics")))
	{
		const FString DiagnosticRoot = FPaths::ProjectSavedDir() / TEXT("Profiling/tree_leaf_fall/");
		FFileHelper::SaveStringToFile(Builder.System->GetSystemSpawnScript()->GetVMExecutableData().LastHlslTranslation, *(DiagnosticRoot + TEXT("SystemSpawn.ush")));
		FFileHelper::SaveStringToFile(Builder.System->GetSystemUpdateScript()->GetVMExecutableData().LastHlslTranslation, *(DiagnosticRoot + TEXT("SystemUpdate.ush")));
		UE_LOG(LogTemp, Display, TEXT("Leaf compiled data: %d; spawn attributes: %d; update attributes: %d; reads: %d"),
			Builder.System->GetEmitterCompiledData().Num(), Data->SpawnScriptProps.Script->GetVMExecutableData().Attributes.Num(),
			Data->UpdateScriptProps.Script->GetVMExecutableData().Attributes.Num(), Data->SpawnScriptProps.Script->GetVMExecutableData().DataUsage.bReadsAttributeData);
	}
	if (!Builder.System->IsValid() || !Builder.System->IsReadyToRun()
		|| Builder.System->GetEmitterCompiledData().Num() != 1 || Builder.System->GetEmitterSpawnInfoAccessors(0).IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("Niagara JSON compile failed: %s; %s"), *OutputAssetPath,
            *DescribeSystem(Builder.System));
        for (UNiagaraScript* Script : {Builder.System->GetSystemSpawnScript(), Builder.System->GetSystemUpdateScript(),
            Data->SpawnScriptProps.Script.Get(), Data->UpdateScriptProps.Script.Get()})
            UE_LOG(LogTemp, Warning, TEXT("Niagara script %s status=%d: %s"), *Script->GetName(),
                int32(Script->GetLastCompileStatus()), *Script->GetVMExecutableData().ErrorMsg);
        return nullptr;
	}
	if (!FLeafNiagaraBuilder::Save(Effect) || !FLeafNiagaraBuilder::Save(Builder.System)) return nullptr;
	UE_LOG(LogTemp, Display, TEXT("Niagara JSON generated and compiled: %s"), *OutputAssetPath);
	return Builder.System;
}
