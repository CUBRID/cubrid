/*
 * Copyright 2016 CUBRID Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

package org.cubrid.ai.autoconfigure;

import org.cubrid.ai.vector.CubridVectorStore;
import org.springframework.boot.context.properties.ConfigurationProperties;

/**
 * Configuration properties for {@link CubridVectorStore} auto-configuration in eGovFrame 5.1 /
 * Spring Boot 3.5 ({@code spring.ai.vectorstore.cubrid.*}).
 */
@ConfigurationProperties(prefix = CubridVectorStoreProperties.CONFIG_PREFIX)
public class CubridVectorStoreProperties {

    public static final String CONFIG_PREFIX = "spring.ai.vectorstore.cubrid";

    private boolean enabled = true;
    private String tableName = "vector_store";
    private int dimensions = 1536;
    private CubridVectorStore.VectorColumnFormat columnFormat =
            CubridVectorStore.VectorColumnFormat.FP32;
    private boolean flexibleDimension = false;
    private CubridVectorStore.DistanceType distanceType = CubridVectorStore.DistanceType.COSINE;
    private boolean initializeSchema = false;
    private final Hnsw hnsw = new Hnsw();

    public static class Hnsw {
        private int m = 16;
        private int efConstruction = 64;
        private String quantization = "INT8";
        private String storage = "AUX_TABLE";
        private int parallel = 0;
        private String wherePredicate;
        private boolean createIndex = true;

        public int getM() {
            return m;
        }

        public void setM(int m) {
            this.m = m;
        }

        public int getEfConstruction() {
            return efConstruction;
        }

        public void setEfConstruction(int efConstruction) {
            this.efConstruction = efConstruction;
        }

        public String getQuantization() {
            return quantization;
        }

        public void setQuantization(String quantization) {
            this.quantization = quantization;
        }

        public String getStorage() {
            return storage;
        }

        public void setStorage(String storage) {
            this.storage = storage;
        }

        public int getParallel() {
            return parallel;
        }

        public void setParallel(int parallel) {
            this.parallel = parallel;
        }

        public String getWherePredicate() {
            return wherePredicate;
        }

        public void setWherePredicate(String wherePredicate) {
            this.wherePredicate = wherePredicate;
        }

        public boolean isCreateIndex() {
            return createIndex;
        }

        public void setCreateIndex(boolean createIndex) {
            this.createIndex = createIndex;
        }

        public CubridVectorStore.HnswConfig toConfig() {
            return new CubridVectorStore.HnswConfig(
                    m, efConstruction, quantization, storage, parallel, wherePredicate, createIndex);
        }
    }

    public boolean isEnabled() {
        return enabled;
    }

    public void setEnabled(boolean enabled) {
        this.enabled = enabled;
    }

    public String getTableName() {
        return tableName;
    }

    public void setTableName(String tableName) {
        this.tableName = tableName;
    }

    public int getDimensions() {
        return dimensions;
    }

    public void setDimensions(int dimensions) {
        this.dimensions = dimensions;
    }

    public CubridVectorStore.VectorColumnFormat getColumnFormat() {
        return columnFormat;
    }

    public void setColumnFormat(CubridVectorStore.VectorColumnFormat columnFormat) {
        this.columnFormat = columnFormat;
    }

    public boolean isFlexibleDimension() {
        return flexibleDimension;
    }

    public void setFlexibleDimension(boolean flexibleDimension) {
        this.flexibleDimension = flexibleDimension;
    }

    public CubridVectorStore.DistanceType getDistanceType() {
        return distanceType;
    }

    public void setDistanceType(CubridVectorStore.DistanceType distanceType) {
        this.distanceType = distanceType;
    }

    public boolean isInitializeSchema() {
        return initializeSchema;
    }

    public void setInitializeSchema(boolean initializeSchema) {
        this.initializeSchema = initializeSchema;
    }

    public Hnsw getHnsw() {
        return hnsw;
    }
}
