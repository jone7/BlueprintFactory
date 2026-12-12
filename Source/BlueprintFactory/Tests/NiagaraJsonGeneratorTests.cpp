#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "../NiagaraJsonGenerator.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonSerializer.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLeafJsonContractTest, "Cooker.TreeLeafFall.JsonContract",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// 对实际读入的字段做单点变异，防止配方调整后负例没有改变输入。
bool FLeafJsonContractTest::RunTest(const FString& Parameters)
{
    FString Document, Error;
    if (!TestTrue(TEXT("读取作者模板"), FFileHelper::LoadFileToString(Document,
        *(FPaths::ProjectDir() / TEXT("Config/NiagaraTemplates/NS_TreeLeafFall.json"))))) return false;
    TestTrue(TEXT("正式配置通过"), UNiagaraJsonGenerator::ValidateJsonDefinition(Document, Error));
    TestFalse(TEXT("拒绝任意脚本"), UNiagaraJsonGenerator::ValidateJsonDefinition(Document.Replace(
        TEXT("\"Preset\": \"LeafFall\""), TEXT("\"Preset\": \"LeafFall\", \"HLSL\": \"injected\"")), Error));
    TSharedPtr<FJsonObject> Json;
    if (!TestTrue(TEXT("解析现行叶片配方"), FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Document), Json))) return false;
    const double ExistingRate = Json->GetNumberField(TEXT("SpawnRate"));
    Json->SetNumberField(TEXT("SpawnRate"), -1);
    FString Changed;
    FJsonSerializer::Serialize(Json.ToSharedRef(), TJsonWriterFactory<>::Create(&Changed));
    TestFalse(TEXT("拒绝负发射率"), UNiagaraJsonGenerator::ValidateJsonDefinition(Changed, Error));
    TestTrue(TEXT("发射率拒绝原因"), Error.Contains(TEXT("SpawnRate")));
    Json->SetNumberField(TEXT("SpawnRate"), ExistingRate);
    const double ExistingSpeed = Json->GetNumberField(TEXT("FallSpeed"));
    Json->SetNumberField(TEXT("FallSpeed"), ExistingSpeed + 100000.f);
    Changed.Reset();
    FJsonSerializer::Serialize(Json.ToSharedRef(), TJsonWriterFactory<>::Create(&Changed));
    TestFalse(TEXT("拒绝轨迹超出固定包围盒"), UNiagaraJsonGenerator::ValidateJsonDefinition(Changed, Error));
    TestTrue(TEXT("轨迹拒绝原因"), Error.Contains(TEXT("complete preset trajectory")));
    TestFalse(TEXT("拒绝错误 JSON"), UNiagaraJsonGenerator::ValidateJsonDefinition(TEXT("[]"), Error));
    return !HasAnyErrors();
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSmokeJsonContractTest, "Cooker.ChimneySmoke.JsonContract",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// 使用实际模板对象改变单项约束，检查未知字段、帧越界和完整烟轨迹，而非依赖旧文本数值替换。
bool FSmokeJsonContractTest::RunTest(const FString& Parameters)
{
    FString Document, Error;
    if (!TestTrue(TEXT("读取烟作者模板"), FFileHelper::LoadFileToString(Document,
        *(FPaths::ProjectDir() / TEXT("Config/NiagaraTemplates/NS_ChimneySmoke.json"))))) return false;
    TestTrue(TEXT("正式烟配置通过"), UNiagaraJsonGenerator::ValidateJsonDefinition(Document, Error));
    TSharedPtr<FJsonObject> Json;
    FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Document), Json);
    Json->SetNumberField(TEXT("RiseSpeed"), 1000);
    FString Changed; FJsonSerializer::Serialize(Json.ToSharedRef(), TJsonWriterFactory<>::Create(&Changed));
    TestFalse(TEXT("轨迹越界在写入前拒绝"), UNiagaraJsonGenerator::ValidateJsonDefinition(Changed, Error));
    FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Document), Json);
    Json->SetArrayField(TEXT("FrameRange"), {MakeShared<FJsonValueNumber>(0), MakeShared<FJsonValueNumber>(64)});
    Changed.Empty(); FJsonSerializer::Serialize(Json.ToSharedRef(), TJsonWriterFactory<>::Create(&Changed));
    TestFalse(TEXT("8x8帧索引64越界"), UNiagaraJsonGenerator::ValidateJsonDefinition(Changed, Error));
    FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Document), Json);
    Json->SetStringField(TEXT("HLSL"), TEXT("injected"));
    Changed.Empty(); FJsonSerializer::Serialize(Json.ToSharedRef(), TJsonWriterFactory<>::Create(&Changed));
    TestFalse(TEXT("不接受作者脚本注入"), UNiagaraJsonGenerator::ValidateJsonDefinition(Changed, Error));
    return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLocalSpriteFlipbookJsonContractTest, "Cooker.Niagara.LocalSpriteFlipbook.JsonContract",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// 回归只检查配方解析，不加载资源、不创建资产、不启用粒子。
bool FLocalSpriteFlipbookJsonContractTest::RunTest(const FString& Parameters)
{
    const FString Document = TEXT(R"json({
        "SchemaVersion":1,"Preset":"LocalSpriteFlipbook","Name":"NS_Example",
        "DefaultMaterial":"/Game/Art/VFX/MI_Example.MI_Example",
        "AtlasTexture":"/Game/Art/VFX/T_Example.T_Example","MaterialParameter":"User.Surface.Material",
        "SpawnHalfExtent":[2,3,4],"LocalVelocity":[12,-8,0],
        "Lifetime":[1,2],"SizeRange":[8,4],"SubImageSize":[8,8],"FrameRange":[0,63],
        "FixedBoundsMin":[-20,-40,-20],"FixedBoundsMax":[40,20,20],"FacingMode":"LocalAxes"
    })json");
    FString Error;
    TestTrue(TEXT("8×8 全部帧且缺省不出生"), UNiagaraJsonGenerator::ValidateJsonDefinition(Document, Error));
    TestTrue(TEXT("矩形图集子区及非固定材质键"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("[8,8]"), TEXT("[4,6]")).Replace(TEXT("[0,63]"), TEXT("[2,22]"))
            .Replace(TEXT("User.Surface.Material"), TEXT("User.SpriteMaterial")), Error));
    TestTrue(TEXT("已有 EffectType 仅给出引用"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("\"FacingMode\""), TEXT("\"EffectTypePath\":\"/Game/Art/VFX/NET_Example.NET_Example\",\"FacingMode\"")), Error));
    TestFalse(TEXT("首帧与末帧越序"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("[0,63]"), TEXT("[20,19]")), Error));
    TestFalse(TEXT("末帧越界"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("[0,63]"), TEXT("[0,64]")), Error));
    TestFalse(TEXT("帧索引必须为整数"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("[0,63]"), TEXT("[0,62.5]")), Error));
    TestFalse(TEXT("数值字符串不可代替 vec3 数值"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("[2,3,4]"), TEXT("[\"2\",3,4]")), Error));
    TestFalse(TEXT("显式出生率必须为零"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("\"FacingMode\""), TEXT("\"SpawnRate\":1,\"FacingMode\"")), Error));
    TestFalse(TEXT("字符串零也不接受"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("\"FacingMode\""), TEXT("\"SpawnRate\":\"0\",\"FacingMode\"")), Error));
    TestFalse(TEXT("布尔值不接受字符串"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("\"FacingMode\""), TEXT("\"BlendFrames\":\"false\",\"FacingMode\"")), Error));
    TestFalse(TEXT("拒绝材质与系统参数重名"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("User.Surface.Material"), TEXT("User.SpawnHalfExtent")), Error));
    TestFalse(TEXT("外部模板依赖拒绝"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("/Game/Art/VFX/MI_Example"), TEXT("/NiagaraToolsets/MI_Example")), Error));
    TestFalse(TEXT("负向移动越过固定包围盒"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("[12,-8,0]"), TEXT("[12,-80,0]")), Error));
    TestFalse(TEXT("拒绝外部脚本字段"), UNiagaraJsonGenerator::ValidateJsonDefinition(
        Document.Replace(TEXT("\"FacingMode\""), TEXT("\"HLSL\":\"injected\",\"FacingMode\"")), Error));
    return !HasAnyErrors();
}
#endif
