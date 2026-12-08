// Testes da revisão de dezembro (bugs achados depois da rodada de 05/12).
// Incluído por test_main.cpp logo antes de main(): usa SF_CHECK, g_passed/g_failed e o alias fs de lá.

namespace revisao_dez_detail {

void write_var_u32(std::vector<uint8_t>& b, uint32_t v) {
    while (v >= 0x80) {
        b.push_back(static_cast<uint8_t>(v | 0x80));
        v >>= 7;
    }
    b.push_back(static_cast<uint8_t>(v));
}

void test_photon_valores_sem_bytes() {
    using namespace sf::photon;
    // Hashtable com 10 mil pares BooleanTrue -> BooleanTrue: 2 bytes por par no pacote, mas centenas de
    // bytes de memória por par. Tem que ser recusada pelo teto de valores, não alocada.
    std::vector<uint8_t> pkt{230, 1, 1, 21};
    write_var_u32(pkt, 10000);
    for (int i = 0; i < 10000; ++i) {
        pkt.push_back(28);
        pkt.push_back(28);
    }
    OperationRequest req;
    SF_CHECK(!deserialize_operation_request(ProtocolVersion::V18, pkt.data(), pkt.size(), req),
             "Photon recusa Hashtable gigante de valores que não gastam bytes");

    // Protocolo 1.6: array de 60 mil Null ('*') em 4 bytes
    std::vector<uint8_t> arr{230, 0, 1, 1, 121, 0xEA, 0x60, 42};
    SF_CHECK(!deserialize_operation_request(ProtocolVersion::V16, arr.data(), arr.size(), req),
             "Photon recusa array enorme de Null");

    // Mensagem normal continua funcionando
    OperationRequest ok;
    ok.opCode = 230;
    PhotonValue s;
    s.kind   = ValueKind::String;
    s.strVal = "sala";
    ok.params[255] = s;
    const auto bytes = serialize_operation_request(ProtocolVersion::V18, ok);
    OperationRequest back;
    SF_CHECK(deserialize_operation_request(ProtocolVersion::V18, bytes.data(), bytes.size(), back) &&
                 back.params.count(255) && back.params[255].strVal == "sala",
             "Photon ainda lê operação normal");
}

}  // namespace revisao_dez_detail

void test_revisao_dez(const fs::path& tempRoot) {
    (void)tempRoot;
    std::cout << "\n-- Teste: revisão de dezembro --\n";
    revisao_dez_detail::test_photon_valores_sem_bytes();
}
